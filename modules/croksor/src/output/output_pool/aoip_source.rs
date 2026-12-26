//! Single-owner pool -> datagram adapter. The writer moves blocks through a
//! bounded channel; only the network thread touches Source or flow cursors.
use super::{
    Block,
    network::{Error, MAX_FLOWS, Prepared, ResampleSpan, SINC_HALF_WIDTH, Source},
};
use std::sync::{
    Arc,
    atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering},
    mpsc::{Receiver, SyncSender, TrySendError},
};

const SAMPLE_RATE_HZ: f64 = 48_000.0;
const TIMELINE_HISTORY: usize = 512;
const MAX_PACKET_FRAMES: usize = 256;
const ASRC_MAX_PPM: f64 = 150e-6;
const ASRC_MAX_SLEW_PER_SEC: f64 = 20e-6;
const PI_ZETA: f64 = 0.9;
const PI_OMEGA_N: f64 = 0.1;
const PI_LPF_TAU_SEC: f64 = 0.5;
const PI_KP: f64 = 2.0 * PI_ZETA * PI_OMEGA_N / SAMPLE_RATE_HZ;
const PI_KI: f64 = PI_OMEGA_N * PI_OMEGA_N / SAMPLE_RATE_HZ;
const ASRC_SKEW_HEADROOM: usize = 64;
const MAX_CATCHUP_LAG_FRAMES: u64 = 256;

/// Error returned by [`Adapter::prepare`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PrepareError {
    /// Recoverable source/input error: caller should keep the flow attached.
    Recoverable(String),
    /// Permanent flow configuration or channel mapping violation: caller should detach/expire the flow.
    InvalidConfiguration(String),
}

impl std::fmt::Display for PrepareError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Recoverable(msg) | Self::InvalidConfiguration(msg) => f.write_str(msg),
        }
    }
}

impl std::error::Error for PrepareError {}

pub enum Message {
    Block {
        first: u64,
        frames: usize,
        tail: bool,
        drops: u64,
        block: Box<Block>,
    },
    Finish,
    Reset,
    SelectEpoch {
        epoch: u64,
    },
    RoutedBlock {
        epoch: u64,
        first: u64,
        frames: usize,
        tail: bool,
        drops: u64,
        block: Box<Block>,
    },
}
#[derive(Default)]
pub struct Metrics {
    pub fault: AtomicU32,
    pub accepted: AtomicU64,
    pub sent: AtomicU64,
    pub recycled: AtomicU64,
    pub drained: AtomicBool,
    pub silence_packets: AtomicU64,
    pub underflows: AtomicU64,
    pub overflows: AtomicU64,
    pub channel_drops: AtomicU64,
    pub reset_channel_drops: AtomicU64,
    pub clock_jumps: AtomicU64,
    pub mmcss_registered: AtomicBool,
    pub mmcss_reverted: AtomicBool,
}
pub const STANDBY_STATUS_V1_LEN: usize = 8;
pub const STANDBY_STATUS_V2_LEN: usize = 12;
pub const CLOCK_MATCHING_ASRC_PI: u64 = 1;

// Output fault codes: 1=handoff unavailable, 2=pool contract,
// 4=invalid anchor range, 5=unsupported format. Recoverable source gaps and
// ordinary clock discontinuities have separate counters and do not fail capture.
impl Metrics {
    pub fn fail(&self, code: u32) {
        let _ = self
            .fault
            .compare_exchange(0, code, Ordering::AcqRel, Ordering::Acquire);
    }

    pub fn on_reset_enqueued(&self) {
        self.reset_channel_drops.store(
            self.channel_drops.load(Ordering::Acquire),
            Ordering::Release,
        );
        self.drained.store(false, Ordering::Release);
        self.fault.store(0, Ordering::Release);
    }

    pub fn standby_status_v1(&self, active: bool) -> [u64; STANDBY_STATUS_V1_LEN] {
        [
            self.fault.load(Ordering::Acquire) as u64,
            self.sent.load(Ordering::Relaxed),
            self.accepted.load(Ordering::Relaxed),
            self.recycled.load(Ordering::Relaxed),
            self.silence_packets.load(Ordering::Relaxed),
            self.underflows.load(Ordering::Relaxed),
            self.clock_jumps.load(Ordering::Relaxed),
            u64::from(active),
        ]
    }

    pub fn standby_status_v2(&self, active: bool) -> [u64; STANDBY_STATUS_V2_LEN] {
        let base = self.standby_status_v1(active);
        [
            base[0],
            base[1],
            base[2],
            base[3],
            base[4],
            base[5],
            base[6],
            base[7],
            self.overflows.load(Ordering::Relaxed),
            u64::from(self.mmcss_registered.load(Ordering::Acquire)),
            u64::from(self.mmcss_reverted.load(Ordering::Acquire)),
            CLOCK_MATCHING_ASRC_PI,
        ]
    }
}

pub unsafe fn write_standby_status_v1(metrics: &Metrics, active: bool, out: *mut u64) -> i32 {
    if out.is_null() {
        return -1;
    }
    let values = metrics.standby_status_v1(active);
    unsafe {
        std::ptr::copy_nonoverlapping(values.as_ptr(), out, values.len());
    }
    0
}

pub unsafe fn write_standby_status_v2(
    metrics: &Metrics,
    active: bool,
    out: *mut u64,
    capacity: usize,
    written: *mut usize,
) -> i32 {
    if capacity > 0 && out.is_null() {
        return -1;
    }
    let values = metrics.standby_status_v2(active);
    let count = values.len().min(capacity);
    if count > 0 {
        unsafe {
            std::ptr::copy_nonoverlapping(values.as_ptr(), out, count);
        }
    }
    if !written.is_null() {
        unsafe {
            *written = count;
        }
    }
    0
}
pub struct Publisher {
    pub tx: SyncSender<Message>,
    pub metrics: Arc<Metrics>,
}
pub(super) fn recycle(block: Box<Block>) {
    let tx = block.recycle.clone();
    let _ = tx.try_send(block);
}
impl Publisher {
    pub fn send_reset(&self) -> Result<(), TrySendError<Message>> {
        self.tx.try_send(Message::Reset)?;
        self.metrics.on_reset_enqueued();
        Ok(())
    }
    pub(super) fn try_publish_routed(
        &self,
        epoch: u64,
        first: u64,
        frames: usize,
        tail: bool,
        block: Box<Block>,
    ) -> Result<bool, String> {
        if self.metrics.fault.load(Ordering::Acquire) != 0 {
            recycle(block);
            return Ok(false);
        }
        let drops = self.metrics.channel_drops.load(Ordering::Acquire);
        match self.tx.try_send(Message::RoutedBlock {
            epoch,
            first,
            frames,
            tail,
            drops,
            block,
        }) {
            Ok(()) => Ok(true),
            Err(TrySendError::Full(Message::RoutedBlock { block, .. })) => {
                recycle(block);
                self.metrics.channel_drops.fetch_add(1, Ordering::Release);
                self.metrics.overflows.fetch_add(1, Ordering::Relaxed);
                Ok(false)
            }
            Err(TrySendError::Disconnected(Message::RoutedBlock { block, .. })) => {
                recycle(block);
                self.metrics.fail(1);
                Ok(false)
            }
            _ => unreachable!(),
        }
    }
    pub fn publish(
        &self,
        first: u64,
        frames: usize,
        tail: bool,
        block: Box<Block>,
    ) -> Result<(), String> {
        if self.metrics.fault.load(Ordering::Acquire) != 0 {
            // Network health is reported separately. Do not fail the capture
            // producer or retain its pool while the output is unavailable.
            recycle(block);
            return Ok(());
        }
        let drops = self.metrics.channel_drops.load(Ordering::Acquire);
        match self.tx.try_send(Message::Block {
            first,
            frames,
            tail,
            drops,
            block,
        }) {
            Ok(()) => Ok(()),
            Err(TrySendError::Full(Message::Block { block, .. })) => {
                recycle(block);
                self.metrics.channel_drops.fetch_add(1, Ordering::Release);
                self.metrics.overflows.fetch_add(1, Ordering::Relaxed);
                Ok(())
            }
            Err(TrySendError::Disconnected(Message::Block { block, .. })) => {
                recycle(block);
                self.metrics.fail(1);
                Ok(())
            }
            _ => unreachable!(),
        }
    }
}
struct Flow {
    index: usize,
    started: bool,
    next_ts: Option<u64>,
    fpp: usize,
}
#[derive(Clone, Copy)]
struct TimelineSegment {
    net_ts: u64,
    frames: usize,
    src_pos: f64,
    base_offset: usize,
    step: f64,
}
#[derive(Clone, Copy)]
struct PreparedSlot {
    packet: Option<Prepared>,
    next_ts: u64,
    silence: bool,
}
pub struct Adapter {
    source: Source,
    rx: Receiver<Message>,
    metrics: Arc<Metrics>,
    capacity: usize,
    prebuffer: usize,
    channels: usize,
    block_frames: usize,
    flows: [Option<Flow>; MAX_FLOWS],
    prepared: [Option<PreparedSlot>; MAX_FLOWS],
    round_ts: Option<u64>,
    round_high_ts: u64,
    round_pending: u32,
    pending_msg: Option<Message>,
    anchor: Option<(u64, u64)>,
    timeline: Box<[Option<TimelineSegment>]>,
    timeline_head: usize,
    timeline_next_net: Option<u64>,
    timeline_next_src: f64,
    asrc_ratio: f64,
    pi_error_lpf: f64,
    pi_integral: f64,
    pi_packets: u64,
    pi_integrated_frames: u64,
    input_frame_offset: u64,
    seen_channel_drops: u64,
    faulted: bool,
    epoch: u64,
}
impl Adapter {
    pub fn new(
        channels: usize,
        capacity: usize,
        prebuffer: usize,
        rx: Receiver<Message>,
        metrics: Arc<Metrics>,
    ) -> Result<Self, String> {
        if !(32..=4800).contains(&prebuffer) {
            return Err("AoIP prebuffer out of range".into());
        }
        Ok(Self {
            source: Source::new(channels, capacity).map_err(|e| format!("{e:?}"))?,
            rx,
            metrics,
            capacity,
            prebuffer,
            channels,
            block_frames: 0,
            flows: std::array::from_fn(|_| None),
            prepared: [None; MAX_FLOWS],
            round_ts: None,
            round_high_ts: 0,
            round_pending: 0,
            pending_msg: None,
            anchor: None,
            timeline: vec![None; TIMELINE_HISTORY].into_boxed_slice(),
            timeline_head: 0,
            timeline_next_net: None,
            timeline_next_src: 0.0,
            asrc_ratio: 1.0,
            pi_error_lpf: 0.0,
            pi_integral: 0.0,
            pi_packets: 0,
            pi_integrated_frames: 0,
            input_frame_offset: 0,
            seen_channel_drops: 0,
            faulted: false,
            epoch: 0,
        })
    }
    fn reset_asrc_state(&mut self) {
        self.timeline.fill(None);
        self.timeline_head = 0;
        self.timeline_next_net = None;
        self.timeline_next_src = 0.0;
        self.asrc_ratio = 1.0;
        self.pi_error_lpf = 0.0;
        self.pi_integral = 0.0;
        self.pi_packets = 0;
        self.pi_integrated_frames = 0;
    }
    fn anchor_timeline(&mut self, net_ts: u64, src_cursor: u64) {
        self.reset_asrc_state();
        self.timeline_next_net = Some(net_ts);
        self.timeline_next_src = src_cursor as f64;
    }
    fn max_flow_fpp(&self) -> usize {
        self.flows
            .iter()
            .flatten()
            .map(|f| f.fpp)
            .max()
            .unwrap_or(0)
    }
    fn find_segment_covering(&self, net_ts: u64) -> Option<TimelineSegment> {
        for offset in 1..=TIMELINE_HISTORY {
            let idx = (self.timeline_head + TIMELINE_HISTORY - offset) % TIMELINE_HISTORY;
            if let Some(seg) = self.timeline[idx]
                && net_ts >= seg.net_ts
                && net_ts < seg.net_ts + seg.frames as u64
            {
                return Some(seg);
            }
        }
        None
    }
    fn lookup_or_extrapolate_src_pos(&self, net_ts: u64) -> Option<f64> {
        if let Some(seg) = self.find_segment_covering(net_ts) {
            return Some(
                seg.src_pos
                    + ((seg.base_offset + (net_ts - seg.net_ts) as usize) as f64) * seg.step,
            );
        }
        if let Some(next_net) = self.timeline_next_net
            && net_ts >= next_net
        {
            return Some(self.timeline_next_src + ((net_ts - next_net) as f64) * self.asrc_ratio);
        }
        None
    }
    fn record_extension(&mut self, seg: TimelineSegment) {
        if seg.frames == 0 {
            return;
        }
        let seg_end_net = seg.net_ts + seg.frames as u64;
        let seg_end_src = seg.src_pos + ((seg.base_offset + seg.frames) as f64) * seg.step;
        debug_assert!(self.timeline_next_net.is_none_or(|n| seg.net_ts == n));
        debug_assert!(self.timeline_next_net.is_none_or(|n| seg_end_net > n));
        let prev_idx = (self.timeline_head + TIMELINE_HISTORY - 1) % TIMELINE_HISTORY;
        let mut coalesced = false;
        if let Some(prev) = &mut self.timeline[prev_idx]
            && prev.base_offset == 0
            && seg.base_offset == 0
            && (prev.step - 1.0).abs() == 0.0
            && (seg.step - 1.0).abs() == 0.0
            && prev.src_pos.fract() == 0.0
            && prev.net_ts + prev.frames as u64 == seg.net_ts
            && prev.src_pos + (prev.frames as f64) == seg.src_pos
            && let Some(merged_frames) = prev.frames.checked_add(seg.frames)
        {
            prev.frames = merged_frames;
            coalesced = true;
        }
        if !coalesced {
            self.timeline[self.timeline_head] = Some(seg);
            self.timeline_head = (self.timeline_head + 1) % TIMELINE_HISTORY;
        }
        self.timeline_next_net = Some(seg_end_net);
        self.timeline_next_src = seg_end_src;
    }
    fn build_packet_spans(
        &self,
        timestamp: u64,
        frames: usize,
        spans_out: &mut [ResampleSpan; MAX_PACKET_FRAMES],
    ) -> Option<(usize, Option<TimelineSegment>)> {
        let frontier_net = self.timeline_next_net?;
        let pkt_end = timestamp.checked_add(frames as u64)?;
        let mut cursor = timestamp;
        let mut count = 0usize;
        let covered_end = pkt_end.min(frontier_net);
        while cursor < covered_end {
            let seg = self.find_segment_covering(cursor)?;
            let seg_end = seg.net_ts + seg.frames as u64;
            let take = (covered_end.min(seg_end) - cursor) as usize;
            let base_offset = seg.base_offset + (cursor - seg.net_ts) as usize;
            if count >= spans_out.len() {
                return None;
            }
            spans_out[count] = ResampleSpan {
                base_pos: seg.src_pos,
                base_offset,
                step: seg.step,
                frames: take,
            };
            count += 1;
            cursor += take as u64;
        }
        let extension = if pkt_end > frontier_net {
            let ext_frames = usize::try_from(pkt_end - frontier_net).ok()?;
            let ext_seg = TimelineSegment {
                net_ts: frontier_net,
                frames: ext_frames,
                src_pos: self.timeline_next_src,
                base_offset: 0,
                step: self.asrc_ratio,
            };
            let base_offset = (cursor - frontier_net) as usize;
            let take = (pkt_end - cursor) as usize;
            if count >= spans_out.len() {
                return None;
            }
            spans_out[count] = ResampleSpan {
                base_pos: ext_seg.src_pos,
                base_offset,
                step: ext_seg.step,
                frames: take,
            };
            count += 1;
            Some(ext_seg)
        } else {
            None
        };
        if count == 0 {
            return None;
        }
        Some((count, extension))
    }
    fn is_round_active(&self) -> bool {
        self.round_ts.is_some() && self.round_pending != 0
    }
    fn clear_round(&mut self) {
        self.round_ts = None;
        self.round_high_ts = 0;
        self.round_pending = 0;
    }
    fn refresh_round_ts(&mut self) {
        if self.round_pending == 0 {
            self.clear_round();
            return;
        }
        let mut min_ts: Option<u64> = None;
        for (i, flow) in self.flows.iter().enumerate() {
            if (self.round_pending & (1u32 << i)) == 0 {
                continue;
            }
            if let Some(f) = flow
                && let Some(nt) = f.next_ts
            {
                min_ts = Some(min_ts.map_or(nt, |cur| cur.min(nt)));
            } else {
                return;
            }
        }
        if let Some(min_ts) = min_ts {
            self.round_ts = Some(min_ts);
        }
    }
    fn begin_or_join_round(&mut self, flow: usize, timestamp: u64, frames: usize) {
        let end_ts = timestamp.saturating_add(frames as u64);
        if let Some(rts) = self.round_ts
            && self.round_pending != 0
        {
            let round_start = rts.min(timestamp);
            self.round_ts = Some(round_start);
            self.round_high_ts = self.round_high_ts.max(end_ts);
            self.round_pending |= 1u32 << flow;
            for (i, other) in self.flows.iter().enumerate() {
                if i == flow {
                    continue;
                }
                if let Some(other) = other
                    && (other.next_ts.is_none()
                        || other
                            .next_ts
                            .is_some_and(|nt| nt >= round_start && nt < self.round_high_ts))
                {
                    self.round_pending |= 1u32 << i;
                }
            }
            return;
        }
        let mut mask = 1u32 << flow;
        for (i, other) in self.flows.iter().enumerate() {
            if i == flow {
                continue;
            }
            if let Some(other) = other
                && (other.next_ts.is_none()
                    || other
                        .next_ts
                        .is_some_and(|nt| nt >= timestamp && nt < end_ts))
            {
                mask |= 1u32 << i;
            }
        }
        self.round_ts = Some(timestamp);
        self.round_high_ts = end_ts;
        self.round_pending = mask;
    }
    fn expire_stale_round_for_prepare(&mut self, flow: usize, timestamp: u64) {
        let stale_lag = self
            .round_ts
            .is_some_and(|rts| timestamp.saturating_sub(rts) > MAX_CATCHUP_LAG_FRAMES);
        let retry_under_pressure = self.pending_msg.is_some()
            && flow < MAX_FLOWS
            && self.prepared[flow].is_some()
            && self.round_pending == (1u32 << flow);
        if stale_lag || retry_under_pressure {
            self.clear_round();
        }
    }
    fn sync_timeline_to_oldest(&mut self, oldest: u64) {
        let oldest_f = oldest as f64;
        for slot in self.timeline.iter_mut() {
            let Some(mut seg) = *slot else {
                continue;
            };
            if seg.frames == 0 {
                *slot = None;
                continue;
            }
            let start_pos = seg.src_pos + (seg.base_offset as f64) * seg.step;
            if start_pos >= oldest_f {
                continue;
            }
            let last_pos = seg.src_pos + ((seg.base_offset + seg.frames - 1) as f64) * seg.step;
            if last_pos < oldest_f {
                *slot = None;
                continue;
            }
            if (seg.step - 1.0).abs() == 0.0 && seg.src_pos.fract() == 0.0 {
                let start_frame = (seg.src_pos as u64).saturating_add(seg.base_offset as u64);
                let drop = (oldest - start_frame) as usize;
                seg.net_ts += drop as u64;
                seg.frames -= drop;
                seg.src_pos = oldest_f;
                seg.base_offset = 0;
            } else {
                let mut drop =
                    (((oldest_f - start_pos) / seg.step).ceil() as usize).min(seg.frames);
                while drop > 0
                    && seg.src_pos + ((seg.base_offset + drop - 1) as f64) * seg.step >= oldest_f
                {
                    drop -= 1;
                }
                while drop < seg.frames
                    && seg.src_pos + ((seg.base_offset + drop) as f64) * seg.step < oldest_f
                {
                    drop += 1;
                }
                if drop >= seg.frames {
                    *slot = None;
                    continue;
                }
                seg.net_ts += drop as u64;
                seg.frames -= drop;
                seg.base_offset += drop;
            }
            *slot = Some(seg);
        }
        if self.timeline_next_src < oldest_f {
            self.timeline_next_src = oldest_f;
            if let Some(next_net) = self.timeline_next_net {
                self.anchor = Some((next_net, oldest));
            }
        } else if self.anchor.is_some_and(|(_, src)| src < oldest) {
            if let Some(earliest) = self.timeline.iter().flatten().min_by_key(|seg| seg.net_ts) {
                let earliest_src = earliest.src_pos + (earliest.base_offset as f64) * earliest.step;
                self.anchor = Some((earliest.net_ts, earliest_src.floor() as u64));
            } else if let Some(next_net) = self.timeline_next_net {
                self.anchor = Some((next_net, self.timeline_next_src.floor() as u64));
            }
        }
        for slot in self.prepared.iter_mut().flatten() {
            slot.packet = None;
        }
    }
    fn min_sinc_trough(max_fpp: usize) -> usize {
        SINC_HALF_WIDTH + 1 + ASRC_SKEW_HEADROOM + max_fpp
    }
    fn pi_target_fill(&self) -> f64 {
        let max_fpp = self.max_flow_fpp().max(1);
        let block = self.block_frames.max(max_fpp);
        let sawtooth_half = (block as f64) * 0.5;
        let min_target = sawtooth_half + (Self::min_sinc_trough(max_fpp) as f64);
        (self.prebuffer as f64).max(min_target)
    }
    fn min_start_frames(&self, frames: usize, asrc_active: bool) -> u64 {
        let max_fpp = self.max_flow_fpp().max(frames);
        let single_block = self.block_frames.max(1);
        if self.prebuffer <= max_fpp && self.block_frames <= 128 && !asrc_active {
            return self.prebuffer.max(frames) as u64;
        }
        let block = self.block_frames.max(max_fpp);
        let cadence_required = block.saturating_add(Self::min_sinc_trough(max_fpp));
        let queue_budget = self
            .capacity
            .saturating_sub(1)
            .max(1)
            .saturating_mul(single_block);
        let producer_budget = self
            .prebuffer
            .div_ceil(single_block)
            .saturating_add(2)
            .saturating_mul(single_block);
        let budget = queue_budget.min(producer_budget);
        let effective = self.prebuffer.max(cadence_required.min(budget)).max(frames);
        if asrc_active {
            effective.max(frames + SINC_HALF_WIDTH + 1) as u64
        } else {
            effective as u64
        }
    }
    fn update_pi(&mut self, delta_frames: usize) {
        if self.source.is_finished() || delta_frames == 0 {
            return;
        }
        self.pi_integrated_frames = self
            .pi_integrated_frames
            .saturating_add(delta_frames as u64);
        self.pi_packets = self.pi_packets.saturating_add(1);
        if self.pi_packets < 2 {
            return;
        }
        let dt = (delta_frames as f64) / SAMPLE_RATE_HZ;
        let fill = (self.source.next_frame() as f64) - self.timeline_next_src;
        let target_fill = self.pi_target_fill();
        let error = fill - target_fill;
        let alpha = dt / (PI_LPF_TAU_SEC + dt);
        self.pi_error_lpf += alpha * (error - self.pi_error_lpf);
        let ref_fpp = self.max_flow_fpp().max(delta_frames);
        let engage_fill = (self.block_frames.max(ref_fpp) + SINC_HALF_WIDTH + 1) as f64;
        if (self.asrc_ratio - 1.0).abs() == 0.0
            && self.timeline_next_src.fract() == 0.0
            && fill < engage_fill
        {
            return;
        }
        let prop = PI_KP * self.pi_error_lpf;
        let unclamped = prop + self.pi_integral;
        let saturated_high = unclamped >= ASRC_MAX_PPM && self.pi_error_lpf > 0.0;
        let saturated_low = unclamped <= -ASRC_MAX_PPM && self.pi_error_lpf < 0.0;
        if !saturated_high && !saturated_low {
            self.pi_integral = (self.pi_integral + PI_KI * self.pi_error_lpf * dt)
                .clamp(-ASRC_MAX_PPM, ASRC_MAX_PPM);
        }
        let desired = (prop + self.pi_integral).clamp(-ASRC_MAX_PPM, ASRC_MAX_PPM);
        let current = self.asrc_ratio - 1.0;
        let max_step = ASRC_MAX_SLEW_PER_SEC * dt;
        let next = (current + (desired - current).clamp(-max_step, max_step))
            .clamp(-ASRC_MAX_PPM, ASRC_MAX_PPM);
        self.asrc_ratio = 1.0 + next;
    }
    fn push_block(&mut self, first: u64, frames: usize, tail: bool, drops: u64, block: Box<Block>) {
        let mut adjusted = first.wrapping_sub(self.input_frame_offset);
        if first >= self.input_frame_offset
            && adjusted > self.source.next_frame()
            && drops > self.seen_channel_drops
        {
            self.input_frame_offset = first - self.source.next_frame();
            adjusted = self.source.next_frame();
        }
        self.seen_channel_drops = self.seen_channel_drops.max(drops);
        match self.source.push(adjusted, frames, tail, block) {
            Ok(()) => {
                if !tail {
                    self.block_frames = self.block_frames.max(frames);
                } else if self.block_frames == 0 {
                    self.block_frames = frames;
                }
            }
            Err(rejected) if rejected.error == Error::QueueFull => {
                debug_assert!(!self.is_round_active());
                self.metrics.overflows.fetch_add(1, Ordering::Relaxed);
                if let Some(oldest) = self.source.evict_oldest() {
                    self.sync_timeline_to_oldest(oldest);
                    if let Err(retry) = self.source.push(adjusted, frames, tail, rejected.block) {
                        recycle(retry.block);
                        self.metrics.fail(2);
                        self.source.abort();
                        self.prepared.fill(None);
                        self.clear_round();
                        self.recycle_pending_msg();
                        self.faulted = true;
                    } else if !tail {
                        self.block_frames = self.block_frames.max(frames);
                    } else if self.block_frames == 0 {
                        self.block_frames = frames;
                    }
                } else {
                    recycle(rejected.block);
                    self.metrics.fail(2);
                    self.source.abort();
                    self.prepared.fill(None);
                    self.clear_round();
                    self.recycle_pending_msg();
                    self.faulted = true;
                }
            }
            Err(rejected) => {
                recycle(rejected.block);
                self.metrics.fail(2);
                self.source.abort();
                self.prepared.fill(None);
                self.clear_round();
                self.recycle_pending_msg();
                self.faulted = true;
            }
        }
    }
    fn update(&self) {
        let (accepted, recycled, _) = self.source.counts();
        self.metrics.accepted.store(accepted, Ordering::Relaxed);
        self.metrics.recycled.store(recycled, Ordering::Relaxed);
        self.metrics
            .drained
            .store(self.source.drained(), Ordering::Release);
    }
    fn recycle_pending_msg(&mut self) {
        if let Some(Message::Block { block, .. } | Message::RoutedBlock { block, .. }) =
            self.pending_msg.take()
        {
            recycle(block);
        }
    }
    fn fail_invalid_config<T>(&mut self, code: u32, message: &str) -> Result<T, PrepareError> {
        self.metrics.fail(code);
        self.source.abort();
        self.prepared.fill(None);
        self.clear_round();
        self.recycle_pending_msg();
        self.faulted = true;
        self.update();
        Err(PrepareError::InvalidConfiguration(message.into()))
    }
    pub fn poll(&mut self) {
        for _ in 0..256 {
            let msg = match self.pending_msg.take() {
                Some(msg) => msg,
                None => match self.rx.try_recv() {
                    Ok(msg) => msg,
                    Err(_) => break,
                },
            };
            let faulted = self.faulted || self.metrics.fault.load(Ordering::Acquire) != 0;
            if faulted {
                self.faulted = true;
            }
            match msg {
                Message::Block {
                    first,
                    frames,
                    tail,
                    drops,
                    block,
                } => {
                    if faulted {
                        recycle(block);
                        continue;
                    }
                    if self.source.is_full() && self.is_round_active() {
                        self.pending_msg = Some(Message::Block {
                            first,
                            frames,
                            tail,
                            drops,
                            block,
                        });
                        break;
                    }
                    self.push_block(first, frames, tail, drops, block);
                }
                Message::RoutedBlock {
                    epoch,
                    first,
                    frames,
                    tail,
                    drops,
                    block,
                } => {
                    if epoch != self.epoch || faulted {
                        recycle(block);
                        continue;
                    }
                    if self.source.is_full() && self.is_round_active() {
                        self.pending_msg = Some(Message::RoutedBlock {
                            epoch,
                            first,
                            frames,
                            tail,
                            drops,
                            block,
                        });
                        break;
                    }
                    self.push_block(first, frames, tail, drops, block);
                }
                Message::Finish => self.source.finish(),
                Message::SelectEpoch { epoch } => {
                    self.reset();
                    self.epoch = epoch;
                }
                Message::Reset => {
                    self.reset();
                    self.epoch = 0;
                }
            }
        }
        if self.metrics.fault.load(Ordering::Acquire) != 0 {
            self.faulted = true;
            self.source.abort();
        }
        self.update();
    }
    fn reset(&mut self) {
        self.source.reset_in_place();
        self.prepared.fill(None);
        self.clear_round();
        self.recycle_pending_msg();
        self.anchor = None;
        self.block_frames = 0;
        self.reset_asrc_state();
        self.input_frame_offset = 0;
        self.seen_channel_drops = self
            .seen_channel_drops
            .max(self.metrics.reset_channel_drops.load(Ordering::Acquire));
        self.faulted = false;
        for flow in self.flows.iter_mut().flatten() {
            flow.index = self.source.add_flow(0).unwrap();
            flow.started = false;
        }
        self.metrics.fault.store(0, Ordering::Release);
    }
    pub fn prepare(
        &mut self,
        flow: usize,
        timestamp: u64,
        frames: usize,
        channels: &[Option<usize>],
        bytes: usize,
        payload: &mut [u8],
    ) -> Result<bool, PrepareError> {
        self.expire_stale_round_for_prepare(flow, timestamp);
        self.poll();
        if flow >= MAX_FLOWS
            || bytes != 3
            || !(2..=256).contains(&frames)
            || channels.is_empty()
            || channels.len() > 8
            || channels.iter().flatten().any(|c| *c >= self.channels)
            || payload.len() < frames * channels.len() * 3
        {
            return self.fail_invalid_config(5, "Native AoIP requires valid 24-bit packet mapping");
        }
        if self.faulted || self.metrics.fault.load(Ordering::Acquire) != 0 {
            self.faulted = true;
            return self.silence(flow, timestamp, frames, payload);
        }
        if self.flows[flow].is_none() {
            let index = self
                .source
                .add_flow(self.source.next_frame())
                .map_err(|e| PrepareError::Recoverable(format!("{e:?}")))?;
            self.flows[flow] = Some(Flow {
                index,
                started: false,
                next_ts: None,
                fpp: frames,
            });
        } else {
            self.flows[flow].as_mut().unwrap().fpp = frames;
        }
        let f = self.flows[flow].as_ref().unwrap();
        let index = f.index;
        if f.next_ts.is_some_and(|ts| ts != timestamp) {
            self.metrics.clock_jumps.fetch_add(1, Ordering::Relaxed);
            self.rebuffer();
            for f in self.flows.iter_mut().flatten() {
                f.next_ts = None;
            }
        }
        let f = self.flows[flow].as_ref().unwrap();
        if self.source.drained() {
            return self.silence(flow, timestamp, frames, payload);
        }
        if !f.started {
            let asrc_active = (self.asrc_ratio - 1.0).abs() != 0.0
                || self.anchor.is_some()
                    && self
                        .lookup_or_extrapolate_src_pos(timestamp)
                        .is_some_and(|p| p.fract() != 0.0);
            if let Some((network, _source)) = self.anchor {
                if timestamp < network {
                    return self.silence(flow, timestamp, frames, payload);
                }
                let Some(pos) = self.lookup_or_extrapolate_src_pos(timestamp) else {
                    return self.silence(flow, timestamp, frames, payload);
                };
                let target = pos.floor() as u64;
                let available = self.source.next_frame().saturating_sub(target);
                let join_required = if asrc_active {
                    (frames + SINC_HALF_WIDTH + 1) as u64
                } else {
                    frames as u64
                };
                if available == 0 || (available < join_required && !self.source.is_finished()) {
                    let _ = self
                        .source
                        .seek(index, target.min(self.source.next_frame()));
                    return self.silence(flow, timestamp, frames, payload);
                }
                if self.source.seek(index, target).is_err() {
                    return self.silence(flow, timestamp, frames, payload);
                }
            } else {
                let available = self
                    .source
                    .available(index)
                    .map_err(|e| PrepareError::Recoverable(format!("{e:?}")))?;
                let min_start = self.min_start_frames(frames, asrc_active);
                if available < min_start && !self.source.is_finished() {
                    return self.silence(flow, timestamp, frames, payload);
                }
                if available == 0 {
                    return self.silence(flow, timestamp, frames, payload);
                }
                let cursor = self.source.cursor(index).unwrap();
                self.anchor = Some((timestamp, cursor));
                self.anchor_timeline(timestamp, cursor);
            }
            self.flows[flow].as_mut().unwrap().started = true;
        }
        let mut spans = [ResampleSpan {
            base_pos: 0.0,
            base_offset: 0,
            step: 1.0,
            frames: 0,
        }; MAX_PACKET_FRAMES];
        let Some((span_count, extension)) = self.build_packet_spans(timestamp, frames, &mut spans)
        else {
            if !self.source.is_finished() {
                self.metrics.underflows.fetch_add(1, Ordering::Relaxed);
                self.rebuffer();
            } else {
                let _ = self.source.seek(index, self.source.next_frame());
                self.update();
            }
            return self.silence(flow, timestamp, frames, payload);
        };
        let first_span = spans[0];
        let first_src_pos = first_span.base_pos + (first_span.base_offset as f64) * first_span.step;
        if self.source.is_finished() && first_src_pos >= self.source.next_frame() as f64 {
            let _ = self.source.seek(index, self.source.next_frame());
            self.update();
            return self.silence(flow, timestamp, frames, payload);
        }
        let packet = match self.source.prepare_s24_resampled_spans(
            index,
            &spans[..span_count],
            channels,
            payload,
            true,
        ) {
            Ok(p) => p,
            Err(Error::SourceUnavailable) if !self.source.is_finished() => {
                self.metrics.underflows.fetch_add(1, Ordering::Relaxed);
                self.rebuffer();
                return self.silence(flow, timestamp, frames, payload);
            }
            Err(Error::SourceUnavailable) => {
                let _ = self.source.seek(index, self.source.next_frame());
                self.update();
                return self.silence(flow, timestamp, frames, payload);
            }
            Err(_) => {
                self.metrics.fail(2);
                self.source.abort();
                self.prepared.fill(None);
                self.clear_round();
                self.recycle_pending_msg();
                self.faulted = true;
                self.update();
                return self.silence(flow, timestamp, frames, payload);
            }
        };
        if let Some(ext) = extension {
            self.record_extension(ext);
            self.update_pi(ext.frames);
        }
        self.prepared[flow] = Some(PreparedSlot {
            packet: Some(packet),
            next_ts: timestamp + frames as u64,
            silence: false,
        });
        self.begin_or_join_round(flow, timestamp, frames);
        Ok(true)
    }
    fn silence(
        &mut self,
        flow: usize,
        timestamp: u64,
        frames: usize,
        payload: &mut [u8],
    ) -> Result<bool, PrepareError> {
        payload.fill(0);
        self.prepared[flow] = Some(PreparedSlot {
            packet: None,
            next_ts: timestamp + frames as u64,
            silence: true,
        });
        Ok(true)
    }
    fn rebuffer(&mut self) {
        let cursor = self
            .flows
            .iter()
            .flatten()
            .filter_map(|f| self.source.cursor(f.index).ok())
            .max()
            .unwrap_or(self.source.next_frame());
        for f in self.flows.iter_mut().flatten() {
            let _ = self.source.seek(f.index, cursor);
            f.started = false;
        }
        self.prepared.fill(None);
        self.clear_round();
        self.anchor = None;
        self.reset_asrc_state();
    }
    pub fn commit(&mut self, flow: usize) {
        if let Some(slot) = self.prepared.get_mut(flow).and_then(Option::take) {
            if slot
                .packet
                .is_some_and(|packet| self.source.commit(packet).is_err())
            {
                self.metrics.fail(2);
                self.source.abort();
                self.prepared.fill(None);
                self.clear_round();
                self.recycle_pending_msg();
                self.faulted = true;
            } else {
                if slot.silence {
                    self.metrics.silence_packets.fetch_add(1, Ordering::Relaxed);
                }
                if let Some(f) = self.flows[flow].as_mut() {
                    f.next_ts = Some(slot.next_ts);
                }
                self.metrics.sent.fetch_add(1, Ordering::Relaxed);
            }
        }
        if flow < MAX_FLOWS {
            let caught_up = self.flows[flow]
                .as_ref()
                .and_then(|f| f.next_ts)
                .is_none_or(|nt| nt >= self.round_high_ts);
            if caught_up {
                self.round_pending &= !(1u32 << flow);
            }
            self.refresh_round_ts();
        }
        if self.pending_msg.is_some() && !self.is_round_active() {
            self.poll();
        }
        self.update();
    }
    pub fn remove(&mut self, flow: usize) {
        if flow >= MAX_FLOWS {
            return;
        }
        self.prepared[flow] = None;
        self.round_pending &= !(1u32 << flow);
        if let Some(f) = self.flows[flow].take() {
            let _ = self.source.remove_flow(f.index);
        }
        self.refresh_round_ts();
        if self.flows.iter().all(Option::is_none) {
            self.anchor = None;
            self.reset_asrc_state();
        }
        if self.pending_msg.is_some() && !self.is_round_active() {
            self.poll();
        }
        self.update();
    }
}
impl Drop for Adapter {
    fn drop(&mut self) {
        self.source.abort();
        if let Some(Message::Block { block, .. } | Message::RoutedBlock { block, .. }) =
            self.pending_msg.take()
        {
            recycle(block);
        }
        while let Ok(message) = self.rx.try_recv() {
            match message {
                Message::Block { block, .. } | Message::RoutedBlock { block, .. } => recycle(block),
                _ => {}
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{Receiver, sync_channel};
    fn setup() -> (
        Publisher,
        Adapter,
        SyncSender<Box<Block>>,
        Receiver<Box<Block>>,
    ) {
        let (tx, rx) = sync_channel(8);
        let m = Arc::new(Metrics::default());
        let (recycle, returned) = sync_channel(16);
        (
            Publisher {
                tx,
                metrics: m.clone(),
            },
            Adapter::new(2, 8, 32, rx, m).unwrap(),
            recycle,
            returned,
        )
    }
    fn block(tx: &SyncSender<Box<Block>>, frames: usize) -> Box<Block> {
        Box::new(Block {
            channels: 2,
            data: vec![0.5; frames * 2],
            recycle: tx.clone(),
        })
    }
    fn prepare(a: &mut Adapter, flow: usize, ts: u64, frames: usize) -> Result<bool, PrepareError> {
        a.prepare(flow, ts, frames, &[Some(0), Some(1)], 3, &mut [0; 1536])
    }
    #[test]
    fn failed_send_retry_keeps_pool_until_commit_and_eof_pads() {
        let (p, mut a, tx, rx) = setup();
        assert!(prepare(&mut a, 0, 1000, 32).unwrap());
        p.publish(0, 35, false, block(&tx, 35)).unwrap();
        assert!(prepare(&mut a, 0, 1000, 32).unwrap());
        assert!(prepare(&mut a, 0, 1000, 32).unwrap());
        assert!(rx.try_recv().is_err());
        a.commit(0);
        p.tx.send(Message::Finish).unwrap();
        let mut bytes = [0xff; 192];
        assert!(
            a.prepare(0, 1032, 32, &[Some(0), Some(1)], 3, &mut bytes)
                .unwrap()
        );
        assert!(bytes[18..].iter().all(|b| *b == 0));
        a.commit(0);
        assert!(rx.try_recv().is_ok());
        assert!(p.metrics.drained.load(Ordering::Acquire));
        assert_eq!(p.metrics.sent.load(Ordering::Relaxed), 2);
    }
    #[test]
    fn underflow_keeps_media_alive_and_records_rebuffer() {
        let (p, mut a, tx, rx) = setup();
        prepare(&mut a, 0, 0, 32).unwrap();
        p.publish(0, 32, false, block(&tx, 32)).unwrap();
        assert!(prepare(&mut a, 0, 0, 32).unwrap());
        a.commit(0);
        assert!(prepare(&mut a, 0, 32, 32).unwrap());
        a.commit(0);
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(p.metrics.underflows.load(Ordering::Acquire), 1);
        assert_eq!(p.metrics.silence_packets.load(Ordering::Acquire), 1);
        assert!(rx.try_recv().is_ok());
    }
    #[test]
    fn same_network_time_uses_same_source_frames_across_flows() {
        let (p, mut a, tx, rx) = setup();
        prepare(&mut a, 0, 1000, 32).unwrap();
        prepare(&mut a, 1, 1000, 32).unwrap();
        p.publish(0, 96, false, block(&tx, 96)).unwrap();
        assert!(prepare(&mut a, 0, 1000, 32).unwrap());
        a.commit(0);
        assert!(prepare(&mut a, 1, 1032, 32).unwrap());
        assert_eq!(
            a.source.cursor(a.flows[1].as_ref().unwrap().index).unwrap(),
            32
        );
        a.commit(1);
        a.remove(1);
        assert!(prepare(&mut a, 0, 1032, 32).unwrap());
        a.commit(0);
        assert!(rx.try_recv().is_err());
        a.remove(0);
        assert!(rx.try_recv().is_ok());
    }
    #[test]
    fn clock_jump_rebuffers_without_terminating_capture() {
        let (p, mut a, tx, rx) = setup();
        prepare(&mut a, 0, 10, 32).unwrap();
        p.publish(0, 96, false, block(&tx, 96)).unwrap();
        prepare(&mut a, 0, 10, 32).unwrap();
        a.commit(0);
        assert!(prepare(&mut a, 0, 100, 32).unwrap());
        a.commit(0);
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(p.metrics.clock_jumps.load(Ordering::Acquire), 1);
        a.remove(0);
        assert!(rx.try_recv().is_ok());
    }
    #[test]
    fn no_subscriptions_and_shutdown_return_owned_blocks() {
        let (p, mut a, tx, rx) = setup();
        p.publish(0, 480, false, block(&tx, 480)).unwrap();
        a.poll();
        assert!(rx.try_recv().is_ok());
        p.publish(480, 480, false, block(&tx, 480)).unwrap();
        drop(a);
        assert!(rx.try_recv().is_ok());
        assert!(p.publish(960, 480, false, block(&tx, 480)).is_ok());
        assert!(rx.try_recv().is_ok());
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 1);
    }
    #[test]
    fn detach_and_new_capture_preserve_continuous_network_time() {
        let (p, mut a, tx, rx) = setup();
        assert!(prepare(&mut a, 0, 0, 32).unwrap());
        a.commit(0);
        p.publish(0, 32, false, block(&tx, 32)).unwrap();
        assert!(prepare(&mut a, 0, 32, 32).unwrap());
        a.commit(0);
        assert!(rx.try_recv().is_ok());
        p.tx.send(Message::Finish).unwrap();
        a.poll();
        assert!(p.metrics.drained.load(Ordering::Acquire));
        assert!(prepare(&mut a, 0, 64, 32).unwrap());
        a.commit(0);
        p.tx.send(Message::Reset).unwrap();
        a.poll();
        p.publish(0, 32, false, block(&tx, 32)).unwrap();
        assert!(prepare(&mut a, 0, 96, 32).unwrap());
        a.commit(0);
        assert!(rx.try_recv().is_ok());
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(p.metrics.silence_packets.load(Ordering::Acquire), 2);
    }

    fn decode_s24(bytes: &[u8]) -> i32 {
        (((bytes[0] as i32) << 24) | ((bytes[1] as i32) << 16) | ((bytes[2] as i32) << 8)) >> 8
    }

    fn run_clock_skew_case(
        channels: usize,
        flow0_map: &[Option<usize>],
        flow1_map: &[Option<usize>],
        ppm: f64,
    ) {
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 32;
        const PREBUFFER: usize = 960;
        const TOTAL_SECONDS: usize = 600;
        const TOTAL_NET_PACKETS: usize = (TOTAL_SECONDS * 48_000) / FPP;

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(channels, 32, PREBUFFER, rx, metrics.clone()).unwrap();
        let mut template = vec![0.0f32; BLOCK_FRAMES * channels];
        for f in 0..BLOCK_FRAMES {
            // 1000 Hz sine (exact 10 cycles per 480 frames at 48 kHz) and periodic ramp.
            let sine = (2.0 * std::f64::consts::PI * 1000.0 * (f as f64) / 48_000.0).sin() * 0.5;
            let ramp = ((f as f64) / 240.0 - 1.0) * 0.25;
            for c in 0..channels {
                template[f * channels + c] = if c % 2 == 0 { sine as f32 } else { ramp as f32 };
            }
        }
        let (free_tx, free_rx) = sync_channel(40);
        for _ in 0..40 {
            free_tx
                .send(Box::new(Block {
                    channels,
                    data: template.clone(),
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }

        let mut payload0 = vec![0u8; FPP * flow0_map.len() * 3];
        let mut payload1 = vec![0u8; FPP * flow1_map.len() * 3];
        // Register both flows before audio starts so both observe the same anchor.
        assert!(
            adapter
                .prepare(0, 0, FPP, flow0_map, 3, &mut payload0)
                .unwrap()
        );
        assert!(
            adapter
                .prepare(1, 0, FPP, flow1_map, 3, &mut payload1)
                .unwrap()
        );

        let mut next_input_frame: u64 = 0;

        // Pre-fill target prebuffer (2 blocks = 960 frames) so playback starts cleanly without initial silence.
        for _ in 0..2 {
            let blk = free_rx.try_recv().unwrap();
            publisher
                .publish(next_input_frame, BLOCK_FRAMES, false, blk)
                .unwrap();
            next_input_frame += BLOCK_FRAMES as u64;
        }

        // Host produces at 48_000 * (1 + ppm * 1e-6) frames/sec relative to PTP network clock.
        let host_rate = 1.0 + ppm * 1e-6;
        let mut host_accum: f64 = 0.0;
        let mut net_ts: u64 = 0;
        let mut max_steady_fill_err: f64 = 0.0;

        for pkt in 0..TOTAL_NET_PACKETS {
            host_accum += (FPP as f64) * host_rate;
            while host_accum >= BLOCK_FRAMES as f64 {
                host_accum -= BLOCK_FRAMES as f64;
                let blk = free_rx.try_recv().expect("free pool must not exhaust");
                publisher
                    .publish(next_input_frame, BLOCK_FRAMES, false, blk)
                    .unwrap();
                next_input_frame += BLOCK_FRAMES as u64;
            }
            assert!(
                adapter
                    .prepare(0, net_ts, FPP, flow0_map, 3, &mut payload0)
                    .unwrap()
            );
            assert!(
                adapter
                    .prepare(1, net_ts, FPP, flow1_map, 3, &mut payload1)
                    .unwrap()
            );
            // Verify 0-frame inter-flow phase alignment: channel 0 (flow0[0]) and channel 8 (flow1[0])
            // carry identical even-channel sine waveforms and must match bit-for-bit.
            for frame_idx in 0..FPP {
                let s0 = decode_s24(&payload0[frame_idx * flow0_map.len() * 3..]);
                let s1 = decode_s24(&payload1[frame_idx * flow1_map.len() * 3..]);
                assert_eq!(
                    s0, s1,
                    "inter-flow phase skew at pkt {pkt} frame {frame_idx}"
                );
            }
            adapter.commit(0);
            adapter.commit(1);
            net_ts += FPP as u64;

            // After convergence (last 5 minutes), verify steady fill within +/-1 block (480 frames).
            if pkt >= TOTAL_NET_PACKETS / 2 {
                let fill = (adapter.source.next_frame() as f64) - adapter.timeline_next_src;
                let err = (fill - PREBUFFER as f64).abs();
                if err > max_steady_fill_err {
                    max_steady_fill_err = err;
                }
            }
        }

        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.silence_packets.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert!(
            max_steady_fill_err <= BLOCK_FRAMES as f64,
            "steady fill error {max_steady_fill_err} exceeded 1 block for {channels}ch at {ppm} ppm"
        );

        // Finish and verify clean EOF drain within 500 ms (24_000 frames = 750 packets).
        publisher.tx.send(Message::Finish).unwrap();
        let mut drain_packets = 0usize;
        while !metrics.drained.load(Ordering::Acquire) && drain_packets < 750 {
            assert!(
                adapter
                    .prepare(0, net_ts, FPP, flow0_map, 3, &mut payload0)
                    .unwrap()
            );
            assert!(
                adapter
                    .prepare(1, net_ts, FPP, flow1_map, 3, &mut payload1)
                    .unwrap()
            );
            adapter.commit(0);
            adapter.commit(1);
            net_ts += FPP as u64;
            drain_packets += 1;
        }
        assert!(
            metrics.drained.load(Ordering::Acquire),
            "EOF failed to drain within 500 ms for {channels}ch at {ppm} ppm"
        );
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
    }

    #[test]
    fn clock_skew_neg_100ppm_12ch_and_16ch_ten_minutes() {
        let map_8: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_4: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let map_8b: [Option<usize>; 8] = std::array::from_fn(|i| Some(8 + i));
        run_clock_skew_case(12, &map_8, &map_4, -100.0);
        run_clock_skew_case(16, &map_8, &map_8b, -100.0);
    }

    #[test]
    fn clock_skew_neg_50ppm_12ch_and_16ch_ten_minutes() {
        let map_8: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_4: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let map_8b: [Option<usize>; 8] = std::array::from_fn(|i| Some(8 + i));
        run_clock_skew_case(12, &map_8, &map_4, -50.0);
        run_clock_skew_case(16, &map_8, &map_8b, -50.0);
    }

    #[test]
    fn clock_skew_pos_50ppm_12ch_and_16ch_ten_minutes() {
        let map_8: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_4: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let map_8b: [Option<usize>; 8] = std::array::from_fn(|i| Some(8 + i));
        run_clock_skew_case(12, &map_8, &map_4, 50.0);
        run_clock_skew_case(16, &map_8, &map_8b, 50.0);
    }

    #[test]
    fn clock_skew_pos_100ppm_12ch_and_16ch_ten_minutes() {
        let map_8: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_4: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let map_8b: [Option<usize>; 8] = std::array::from_fn(|i| Some(8 + i));
        run_clock_skew_case(12, &map_8, &map_4, 100.0);
        run_clock_skew_case(16, &map_8, &map_8b, 100.0);
    }

    #[test]
    fn source_queue_full_evicts_oldest_without_fault() {
        let (tx, rx) = sync_channel(16);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 2, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(8);
        let mut pcm = [0u8; 32 * 2 * 3];
        adapter
            .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        for i in 0..4u64 {
            let b = Box::new(Block {
                channels: 2,
                data: vec![0.25 + (i as f32) * 0.1; 32 * 2],
                recycle: free_tx.clone(),
            });
            publisher.publish(i * 32, 32, false, b).unwrap();
        }
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 2);
        // Two oldest blocks were evicted and recycled immediately.
        assert!(free_rx.try_recv().is_ok());
        assert!(free_rx.try_recv().is_ok());
        assert!(
            adapter
                .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert!(pcm.iter().any(|&b| b != 0));
        adapter.commit(0);
    }

    #[test]
    fn burst_overflow_recovers_without_fault_or_block_leak() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 32;
        const PREBUFFER: usize = 960;
        const POOL_SIZE: usize = 64;

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, 32, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: CHANNELS,
                    data: vec![0.25; BLOCK_FRAMES * CHANNELS],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register flows before burst.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();

        // Inject a 48-block burst faster than the 32-slot channel drains.
        let mut first = 0u64;
        for _ in 0..48 {
            let mut blk = free_rx.try_recv().unwrap();
            blk.data.fill(0.25);
            publisher.publish(first, BLOCK_FRAMES, false, blk).unwrap();
            first += BLOCK_FRAMES as u64;
        }
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert!(metrics.overflows.load(Ordering::Acquire) > 0);

        // Resume nominal 48 kHz pacing for 5 seconds (7500 packets of 32 frames).
        let mut net_ts = 0u64;
        let mut first_nonzero_packet: Option<usize> = None;
        for pkt in 0..7500 {
            if pkt % (BLOCK_FRAMES / FPP) == 0 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(0.5);
                publisher.publish(first, BLOCK_FRAMES, false, blk).unwrap();
                first += BLOCK_FRAMES as u64;
            }
            adapter
                .prepare(0, net_ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter
                .prepare(1, net_ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            if first_nonzero_packet.is_none()
                && payload_a.iter().any(|&b| b != 0)
                && payload_b.iter().any(|&b| b != 0)
            {
                first_nonzero_packet = Some(pkt);
            }
            adapter.commit(0);
            adapter.commit(1);
            net_ts += FPP as u64;
        }
        // 50 ms at 48 kHz / 32 fpp = 75 packets.
        assert!(
            first_nonzero_packet.is_some_and(|p| p < 75),
            "valid PCM did not resume within 50 ms: {first_nonzero_packet:?}"
        );
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        // Finish and drain so all blocks return to the free pool.
        publisher.tx.send(Message::Finish).unwrap();
        let mut guard = 0;
        while !metrics.drained.load(Ordering::Acquire) && guard < 2000 {
            adapter
                .prepare(0, net_ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter
                .prepare(1, net_ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            adapter.commit(0);
            adapter.commit(1);
            net_ts += FPP as u64;
            guard += 1;
        }
        assert!(metrics.drained.load(Ordering::Acquire));
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE, "leaked recycled blocks");
    }

    #[test]
    fn standby_status_v1_preserves_8_u64_layout_for_legacy_callers() {
        let metrics = Metrics::default();
        metrics.fault.store(2, Ordering::Release);
        metrics.sent.store(101, Ordering::Relaxed);
        metrics.accepted.store(202, Ordering::Relaxed);
        metrics.recycled.store(199, Ordering::Relaxed);
        metrics.silence_packets.store(3, Ordering::Relaxed);
        metrics.underflows.store(4, Ordering::Relaxed);
        metrics.clock_jumps.store(5, Ordering::Relaxed);
        metrics.overflows.store(6, Ordering::Relaxed);
        metrics.mmcss_registered.store(true, Ordering::Release);
        metrics.mmcss_reverted.store(true, Ordering::Release);

        const CANARY: u64 = 0xDEAD_BEEF_CAFE_BABE;
        let mut buf = [CANARY; 12];
        let rc = unsafe { write_standby_status_v1(&metrics, true, buf.as_mut_ptr()) };
        assert_eq!(rc, 0);
        assert_eq!(
            &buf[..STANDBY_STATUS_V1_LEN],
            &[2, 101, 202, 199, 3, 4, 5, 1]
        );
        assert_eq!(
            &buf[STANDBY_STATUS_V1_LEN..],
            &[CANARY, CANARY, CANARY, CANARY],
            "v1 export must not write past the 8-element legacy buffer"
        );
        assert_eq!(
            unsafe { write_standby_status_v1(&metrics, true, std::ptr::null_mut()) },
            -1
        );
    }

    #[test]
    fn standby_status_v2_respects_capacity_and_reports_written_len() {
        let metrics = Metrics::default();
        metrics.fault.store(0, Ordering::Release);
        metrics.sent.store(50, Ordering::Relaxed);
        metrics.accepted.store(40, Ordering::Relaxed);
        metrics.recycled.store(38, Ordering::Relaxed);
        metrics.silence_packets.store(1, Ordering::Relaxed);
        metrics.underflows.store(2, Ordering::Relaxed);
        metrics.clock_jumps.store(3, Ordering::Relaxed);
        metrics.overflows.store(7, Ordering::Relaxed);
        metrics.mmcss_registered.store(true, Ordering::Release);
        metrics.mmcss_reverted.store(false, Ordering::Release);

        // Full 12-element new caller.
        let mut full = [0u64; STANDBY_STATUS_V2_LEN];
        let mut written = 0usize;
        let rc = unsafe {
            write_standby_status_v2(&metrics, true, full.as_mut_ptr(), full.len(), &mut written)
        };
        assert_eq!(rc, 0);
        assert_eq!(written, STANDBY_STATUS_V2_LEN);
        assert_eq!(
            full,
            [0, 50, 40, 38, 1, 2, 3, 1, 7, 1, 0, CLOCK_MATCHING_ASRC_PI]
        );

        // Smaller capacity caller (e.g. 9 slots) must not overwrite trailing canaries.
        const CANARY: u64 = 0x55AA_55AA_55AA_55AA;
        let mut small = [CANARY; 12];
        written = 99;
        let rc = unsafe {
            write_standby_status_v2(&metrics, false, small.as_mut_ptr(), 9, &mut written)
        };
        assert_eq!(rc, 0);
        assert_eq!(written, 9);
        assert_eq!(&small[..9], &[0, 50, 40, 38, 1, 2, 3, 0, 7]);
        assert_eq!(&small[9..], &[CANARY, CANARY, CANARY]);

        // Larger future caller (16 slots) sees written == 12 and trailing slots untouched.
        let mut large = [CANARY; 16];
        written = 0;
        let rc = unsafe {
            write_standby_status_v2(
                &metrics,
                true,
                large.as_mut_ptr(),
                large.len(),
                &mut written,
            )
        };
        assert_eq!(rc, 0);
        assert_eq!(written, STANDBY_STATUS_V2_LEN);
        assert_eq!(&large[..12], &full);
        assert_eq!(&large[12..], &[CANARY; 4]);

        // Null written pointer is allowed; zero capacity writes nothing; null out with nonzero capacity fails.
        let mut no_written = [CANARY; 12];
        assert_eq!(
            unsafe {
                write_standby_status_v2(
                    &metrics,
                    true,
                    no_written.as_mut_ptr(),
                    8,
                    std::ptr::null_mut(),
                )
            },
            0
        );
        assert_eq!(&no_written[..8], &full[..8]);
        assert_eq!(&no_written[8..], &[CANARY; 4]);

        written = 42;
        assert_eq!(
            unsafe {
                write_standby_status_v2(&metrics, true, std::ptr::null_mut(), 0, &mut written)
            },
            0
        );
        assert_eq!(written, 0);

        assert_eq!(
            unsafe {
                write_standby_status_v2(&metrics, true, std::ptr::null_mut(), 4, &mut written)
            },
            -1
        );
    }

    #[test]
    fn queue_full_plus_queued_channel_drop_recovers_without_fault_or_leak() {
        const POOL_SIZE: usize = 8;
        let (tx, rx) = sync_channel(2);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 2, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.5; 32 * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut pcm = [0u8; 32 * 2 * 3];
        adapter
            .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        adapter.commit(0);

        // Fill Source (cap 2) with blocks 0 and 1.
        for i in 0..2u64 {
            let blk = free_rx.try_recv().unwrap();
            publisher.publish(i * 32, 32, false, blk).unwrap();
        }
        adapter.poll();

        // Fill channel (cap 2) with blocks 2 and 3, then drop block 4 on channel full.
        for i in 2..5u64 {
            let blk = free_rx.try_recv().unwrap();
            publisher.publish(i * 32, 32, false, blk).unwrap();
        }
        assert_eq!(metrics.channel_drops.load(Ordering::Acquire), 1);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);

        // Poll triggers QueueFull evictions for blocks 2 and 3; channel_drops credit must survive.
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 3);

        // Block 5 arrives after the dropped block 4 gap.
        let blk = free_rx.try_recv().unwrap();
        publisher.publish(5 * 32, 32, false, blk).unwrap();
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 4);

        pcm.fill(0);
        assert!(
            adapter
                .prepare(0, 32, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert!(pcm.iter().any(|&b| b != 0));
        adapter.commit(0);

        publisher.tx.send(Message::Finish).unwrap();
        let mut net_ts = 64u64;
        for _ in 0..16 {
            if metrics.drained.load(Ordering::Acquire) {
                break;
            }
            adapter
                .prepare(0, net_ts, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap();
            adapter.commit(0);
            net_ts += 32;
        }
        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn two_channel_drops_before_single_poll_recover_without_fault_or_leak() {
        const POOL_SIZE: usize = 12;
        let (tx, rx) = sync_channel(2);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 8, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.5; 32 * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut pcm = [0u8; 32 * 2 * 3];
        adapter
            .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        adapter.commit(0);

        // Push block 0 and drain it.
        publisher
            .publish(0, 32, false, free_rx.try_recv().unwrap())
            .unwrap();
        adapter.poll();

        // Fill channel with blocks 1 and 2; drop block 3 (drop #1).
        for i in 1..4u64 {
            publisher
                .publish(i * 32, 32, false, free_rx.try_recv().unwrap())
                .unwrap();
        }
        assert_eq!(metrics.channel_drops.load(Ordering::Acquire), 1);

        // Poll drains blocks 1 and 2; gap after block 2 has not arrived yet.
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        // Fill channel with blocks 4 (gap #1) and 5; drop block 6 (drop #2) before poll().
        for i in 4..7u64 {
            publisher
                .publish(i * 32, 32, false, free_rx.try_recv().unwrap())
                .unwrap();
        }
        assert_eq!(metrics.channel_drops.load(Ordering::Acquire), 2);

        // Single poll absorbs gap #1 (must consume only 1 credit, leaving 1 credit for gap #2).
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        // Block 7 (gap #2) must be absorbed without Fault 2.
        publisher
            .publish(7 * 32, 32, false, free_rx.try_recv().unwrap())
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 2);

        pcm.fill(0);
        assert!(
            adapter
                .prepare(0, 32, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert!(pcm.iter().any(|&b| b != 0));
        adapter.commit(0);

        publisher.tx.send(Message::Finish).unwrap();
        let mut net_ts = 64u64;
        for _ in 0..32 {
            if metrics.drained.load(Ordering::Acquire) {
                break;
            }
            adapter
                .prepare(0, net_ts, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap();
            adapter.commit(0);
            net_ts += 32;
        }
        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn post_fault_direct_reset_recovers_block_zero_and_block_one() {
        const POOL_SIZE: usize = 8;
        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 8, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.25; 32 * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut pcm = [0u8; 32 * 2 * 3];
        adapter
            .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        adapter.commit(0);

        // Trigger a latched Fault 2 via discontinuous block.
        publisher
            .publish(96, 32, false, free_rx.try_recv().unwrap())
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
        metrics.drained.store(true, Ordering::Release);

        // Queue a stale pre-reset block directly into the channel before Reset.
        publisher
            .tx
            .send(Message::Block {
                first: 128,
                frames: 32,
                tail: false,
                drops: 0,
                block: free_rx.try_recv().unwrap(),
            })
            .unwrap();

        // Output::start reset path: enqueues Reset and clears fault & drained immediately.
        publisher.send_reset().unwrap();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert!(!metrics.drained.load(Ordering::Acquire));

        // Publish block 0 and block 1 before adapter.poll() runs.
        let mut b0 = free_rx.try_recv().unwrap();
        b0.data.fill(0.25);
        publisher.publish(0, 32, false, b0).unwrap();
        let mut b1 = free_rx.try_recv().unwrap();
        b1.data.fill(0.5);
        publisher.publish(32, 32, false, b1).unwrap();

        // Adapter processes stale block safely, resets, and plays block 0 and block 1.
        adapter
            .prepare(0, 32, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        assert_eq!(&pcm[..3], &[0x20, 0, 0]);
        adapter.commit(0);

        adapter
            .prepare(0, 64, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        assert_eq!(&pcm[..3], &[0x40, 0, 0]);
        adapter.commit(0);

        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert!(!metrics.drained.load(Ordering::Acquire));

        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn staggered_multiflow_startup_emits_silence_before_anchor_and_aligns_at_anchor() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const PREBUFFER: usize = 96;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, 8, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(4);

        let make_block = |base_frame: usize| {
            let mut data = vec![0.0f32; BLOCK_FRAMES * CHANNELS];
            for f in 0..BLOCK_FRAMES {
                let sine = (2.0 * std::f64::consts::PI * 1000.0 * ((base_frame + f) as f64)
                    / 48_000.0)
                    .sin() as f32
                    * 0.5;
                for c in 0..CHANNELS {
                    data[f * CHANNELS + c] = sine;
                }
            }
            Box::new(Block {
                channels: CHANNELS,
                data,
                recycle: free_tx.clone(),
            })
        };
        let blk0 = make_block(0);
        let blk1 = make_block(BLOCK_FRAMES);

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a0 = vec![0u8; FPP * 8 * 3];
        let mut payload_b_early = vec![0xffu8; FPP * 4 * 3];
        let mut payload_b0 = vec![0u8; FPP * 4 * 3];

        // Register both flows before audio starts.
        assert!(
            adapter
                .prepare(0, 4752, FPP, &map_a, 3, &mut payload_a0)
                .unwrap()
        );
        adapter.commit(0);
        assert!(
            adapter
                .prepare(1, 4704, FPP, &map_b, 3, &mut payload_b_early)
                .unwrap()
        );
        adapter.commit(1);

        // Publish prebuffered audio (two blocks to satisfy cadence + sinc lookahead start threshold).
        publisher.publish(0, BLOCK_FRAMES, false, blk0).unwrap();
        publisher
            .publish(BLOCK_FRAMES as u64, BLOCK_FRAMES, false, blk1)
            .unwrap();

        // Flow 0 anchors at ts = 4800.
        assert!(
            adapter
                .prepare(0, 4800, FPP, &map_a, 3, &mut payload_a0)
                .unwrap()
        );
        assert!(payload_a0.iter().any(|&b| b != 0));
        adapter.commit(0);
        assert_eq!(adapter.anchor, Some((4800, 0)));
        assert!(adapter.flows[0].as_ref().unwrap().started);

        // Unstarted Flow 1 arrives with ts = 4752 < anchor (4800): must emit silence, not Fault 4.
        payload_b_early.fill(0xff);
        assert!(
            adapter
                .prepare(1, 4752, FPP, &map_b, 3, &mut payload_b_early)
                .unwrap()
        );
        assert!(payload_b_early.iter().all(|&b| b == 0));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert!(!adapter.flows[1].as_ref().unwrap().started);
        assert!(adapter.flows[0].as_ref().unwrap().started);
        adapter.commit(1);

        // Flow 1 reaches ts = 4800: locks onto shared timeline in 0-frame phase alignment.
        assert!(
            adapter
                .prepare(1, 4800, FPP, &map_b, 3, &mut payload_b0)
                .unwrap()
        );
        assert!(adapter.flows[1].as_ref().unwrap().started);
        assert!(payload_b0.iter().any(|&b| b != 0));
        for frame_idx in 0..FPP {
            let s0 = decode_s24(&payload_a0[frame_idx * 8 * 3..]);
            let s1 = decode_s24(&payload_b0[frame_idx * 4 * 3..]);
            assert_eq!(s0, s1, "inter-flow phase mismatch at frame {frame_idx}");
        }
        adapter.commit(1);

        // Both flows continue in phase at ts = 4848 without faults or clock jumps.
        let mut payload_a1 = vec![0u8; FPP * 8 * 3];
        let mut payload_b1 = vec![0u8; FPP * 4 * 3];
        assert!(
            adapter
                .prepare(0, 4848, FPP, &map_a, 3, &mut payload_a1)
                .unwrap()
        );
        assert!(
            adapter
                .prepare(1, 4848, FPP, &map_b, 3, &mut payload_b1)
                .unwrap()
        );
        for frame_idx in 0..FPP {
            let s0 = decode_s24(&payload_a1[frame_idx * 8 * 3..]);
            let s1 = decode_s24(&payload_b1[frame_idx * 4 * 3..]);
            assert_eq!(
                s0, s1,
                "inter-flow phase mismatch at ts=4848 frame {frame_idx}"
            );
        }
        adapter.commit(0);
        adapter.commit(1);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);

        adapter.remove(0);
        adapter.remove(1);
        assert!(free_rx.try_recv().is_ok());
    }

    #[test]
    fn burst_channel_drops_do_not_leave_stale_credit_for_unrelated_gap() {
        const POOL_SIZE: usize = 8;
        let (tx, rx) = sync_channel(2);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 8, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.25; 32 * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut pcm = [0u8; 32 * 2 * 3];
        adapter
            .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
            .unwrap();
        adapter.commit(0);

        // Publish 0, 32 (queued) and 64, 96 (dropped as a 2-block burst).
        for first in [0u64, 32, 64, 96] {
            publisher
                .publish(first, 32, false, free_rx.try_recv().unwrap())
                .unwrap();
        }
        assert_eq!(metrics.channel_drops.load(Ordering::Acquire), 2);

        // Drain 0 and 32, then absorb the [64..128) burst gap on block 128.
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        publisher
            .publish(128, 32, false, free_rx.try_recv().unwrap())
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        // Unrelated 160-frame gap at 320 without further channel drops must report Fault 2.
        publisher
            .publish(320, 32, false, free_rx.try_recv().unwrap())
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
        assert_eq!(metrics.channel_drops.load(Ordering::Acquire), 2);

        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    fn run_empty_queue_cadence_case(
        prebuffer: usize,
        block_frames: usize,
        fpp: usize,
        ppm: f64,
        packets: usize,
    ) {
        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 32, prebuffer, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(40);
        for _ in 0..40 {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.25; block_frames * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut payload = vec![0u8; fpp * 2 * 3];
        // Register stereo flow at timestamp 0 from an empty queue.
        adapter
            .prepare(0, 0, fpp, &[Some(0), Some(1)], 3, &mut payload)
            .unwrap();

        let host_rate = 1.0 + ppm * 1e-6;
        let mut host_accum = 0.0f64;
        let mut next_in = 0u64;
        let mut net_ts = 0u64;
        let mut audio_started = false;
        let mut silence_after_start = 0u64;
        let mut prev_silence = metrics.silence_packets.load(Ordering::Relaxed);

        for pkt in 0..packets {
            host_accum += (fpp as f64) * host_rate;
            while host_accum + 1e-9 >= block_frames as f64 {
                host_accum -= block_frames as f64;
                let blk = free_rx.try_recv().expect("free pool must not exhaust");
                publisher
                    .publish(next_in, block_frames, false, blk)
                    .unwrap();
                next_in += block_frames as u64;
            }
            adapter
                .prepare(0, net_ts, fpp, &[Some(0), Some(1)], 3, &mut payload)
                .unwrap();
            let is_audio = payload.iter().any(|&b| b != 0);
            adapter.commit(0);
            let cur_silence = metrics.silence_packets.load(Ordering::Relaxed);
            if audio_started && cur_silence > prev_silence {
                silence_after_start += cur_silence - prev_silence;
            }
            if is_audio {
                audio_started = true;
            }
            prev_silence = cur_silence;
            net_ts += fpp as u64;
            assert_eq!(
                metrics.underflows.load(Ordering::Acquire),
                0,
                "underflow at pkt {pkt} (prebuffer={prebuffer}, block={block_frames}, fpp={fpp}, ppm={ppm})"
            );
        }

        assert!(
            audio_started,
            "audio never started (prebuffer={prebuffer}, block={block_frames}, fpp={fpp}, ppm={ppm})"
        );
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert_eq!(
            silence_after_start, 0,
            "unexpected silence after audio started (prebuffer={prebuffer}, block={block_frames}, fpp={fpp}, ppm={ppm})"
        );
    }

    #[test]
    fn exact_rate_480_to_32_empty_queue_has_zero_underflows() {
        // Primary regression case: 480-frame blocks with prebuffer exactly 480 at 0 ppm for 40,000 packets.
        run_empty_queue_cadence_case(480, 480, 32, 0.0, 40_000);
        for &prebuffer in &[32usize, 64, 128, 960] {
            run_empty_queue_cadence_case(prebuffer, 480, 32, 0.0, 3_000);
        }
    }

    #[test]
    fn small_prebuffer_active_asrc_does_not_trigger_spurious_underflow() {
        // Primary regression case: 32-frame blocks, 32 fpp, prebuffer 64, -100 ppm for 40,000 packets.
        run_empty_queue_cadence_case(64, 32, 32, -100.0, 40_000);
        // Additional small-prebuffer coverage across 32-frame and 480-frame producer blocks
        // and negative/positive clock skews (12 s = 18,000 packets covers the PI peak dip).
        for &(prebuffer, block_frames, ppm) in &[
            (64usize, 32usize, 50.0),
            (64, 480, -100.0),
            (128, 480, -100.0),
            (480, 480, -100.0),
        ] {
            run_empty_queue_cadence_case(prebuffer, block_frames, 32, ppm, 18_000);
        }
    }

    #[test]
    fn rebuffer_after_clock_jump_reserves_cadence_and_lookahead() {
        const FPP: usize = 32;
        const BLOCK_FRAMES: usize = 480;
        const PREBUFFER: usize = 128;

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 32, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(40);
        for _ in 0..40 {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.25; BLOCK_FRAMES * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut payload = [0u8; FPP * 2 * 3];
        adapter
            .prepare(0, 0, FPP, &[Some(0), Some(1)], 3, &mut payload)
            .unwrap();

        let host_rate = 1.0 - 50e-6;
        let mut host_accum = 0.0f64;
        let mut next_in = 0u64;
        let mut net_ts = 0u64;
        let mut resumed_after_jump = false;
        let mut silence_after_resume = 0u64;
        let mut prev_silence = 0u64;

        for pkt in 0..3_000 {
            host_accum += (FPP as f64) * host_rate;
            while host_accum + 1e-9 >= BLOCK_FRAMES as f64 {
                host_accum -= BLOCK_FRAMES as f64;
                let blk = free_rx.try_recv().unwrap();
                publisher
                    .publish(next_in, BLOCK_FRAMES, false, blk)
                    .unwrap();
                next_in += BLOCK_FRAMES as u64;
            }
            if pkt == 500 {
                // Inject a clock jump to force Adapter::rebuffer() mid-stream.
                net_ts += 1024;
            }
            adapter
                .prepare(0, net_ts, FPP, &[Some(0), Some(1)], 3, &mut payload)
                .unwrap();
            let is_audio = payload.iter().any(|&b| b != 0);
            adapter.commit(0);
            let cur_silence = metrics.silence_packets.load(Ordering::Relaxed);
            if pkt > 500 {
                if resumed_after_jump && cur_silence > prev_silence {
                    silence_after_resume += cur_silence - prev_silence;
                }
                if is_audio {
                    resumed_after_jump = true;
                }
            }
            prev_silence = cur_silence;
            net_ts += FPP as u64;
        }
        assert!(resumed_after_jump);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 1);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert_eq!(silence_after_resume, 0);
    }

    #[test]
    fn faulted_adapter_emits_silence_while_preserving_fault_metric_and_attached_flows() {
        const POOL_SIZE: usize = 8;
        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(2, 8, 32, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: 2,
                    data: vec![0.25; 32 * 2],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        let mut pcm = [0xffu8; 32 * 2 * 3];
        assert!(
            adapter
                .prepare(0, 0, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        adapter.commit(0);

        // Publish a NonFinite block to trigger Fault 2 inside prepare_s24_resampled.
        let mut bad = free_rx.try_recv().unwrap();
        bad.data[0] = f32::NAN;
        publisher.publish(0, 32, false, bad).unwrap();

        pcm.fill(0xff);
        assert!(
            adapter
                .prepare(0, 32, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert!(pcm.iter().all(|&b| b == 0));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
        assert!(adapter.flows[0].is_some());
        adapter.commit(0);

        // Subsequent prepare calls while still faulted continue emitting zeroed 24-bit silence.
        pcm.fill(0xaa);
        assert!(
            adapter
                .prepare(0, 64, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert!(pcm.iter().all(|&b| b == 0));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
        assert!(adapter.flows[0].is_some());
        adapter.commit(0);

        // Recovery via send_reset resumes non-zero PCM on the attached flow.
        publisher.send_reset().unwrap();
        let mut healthy = free_rx.try_recv().unwrap();
        healthy.data.fill(0.5);
        publisher.publish(0, 32, false, healthy).unwrap();

        pcm.fill(0);
        assert!(
            adapter
                .prepare(0, 96, 32, &[Some(0), Some(1)], 3, &mut pcm)
                .unwrap()
        );
        assert_eq!(&pcm[..3], &[0x40, 0, 0]);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        adapter.commit(0);

        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn fatal_configuration_violations_still_return_error_and_set_fault_five() {
        let (p, mut a, _tx, _rx) = setup();
        let mut pcm = [0u8; 32 * 2 * 3];

        // Invalid sample width (bytes != 3) must fail with Fault 5 and InvalidConfiguration.
        let err = a.prepare(0, 0, 32, &[Some(0), Some(1)], 2, &mut pcm);
        assert!(matches!(err, Err(PrepareError::InvalidConfiguration(_))));
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 5);

        // Out-of-range channel mapping must also return InvalidConfiguration even when already faulted.
        let err = a.prepare(0, 32, 32, &[Some(0), Some(99)], 3, &mut pcm);
        assert!(matches!(err, Err(PrepareError::InvalidConfiguration(_))));
        assert_eq!(p.metrics.fault.load(Ordering::Acquire), 5);

        // Fresh adapter with out-of-range channel mapping sets Fault 5 directly.
        let (p2, mut a2, _tx2, _rx2) = setup();
        let err = a2.prepare(0, 0, 32, &[Some(0), Some(2)], 3, &mut pcm);
        assert!(matches!(err, Err(PrepareError::InvalidConfiguration(_))));
        assert_eq!(p2.metrics.fault.load(Ordering::Acquire), 5);
    }

    fn run_mixed_fpp_case(
        fpp0: usize,
        fpp1: usize,
        prebuffer: usize,
        ppm: f64,
        total_seconds: usize,
        small_first: bool,
        start_from_empty: bool,
    ) {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const POOL_SIZE: usize = 48;
        let total_frames = (total_seconds * 48_000) as u64;
        let map0: [Option<usize>; 8] = std::array::from_fn(Some);
        let map1: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, 32, prebuffer, rx, metrics.clone()).unwrap();

        let mut template = vec![0.0f32; BLOCK_FRAMES * CHANNELS];
        for f in 0..BLOCK_FRAMES {
            let sine = (2.0 * std::f64::consts::PI * 1000.0 * (f as f64) / 48_000.0).sin() * 0.5;
            let ramp = ((f as f64) / 240.0 - 1.0) * 0.25;
            for c in 0..CHANNELS {
                template[f * CHANNELS + c] = if c % 2 == 0 { sine as f32 } else { ramp as f32 };
            }
        }
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: CHANNELS,
                    data: template.clone(),
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }

        let mut payload0 = vec![0u8; fpp0 * map0.len() * 3];
        let mut payload1 = vec![0u8; fpp1 * map1.len() * 3];
        // Register both flows before audio starts so both observe the shared anchor.
        assert!(
            adapter
                .prepare(0, 0, fpp0, &map0, 3, &mut payload0)
                .unwrap()
        );
        assert!(
            adapter
                .prepare(1, 0, fpp1, &map1, 3, &mut payload1)
                .unwrap()
        );

        let mut next_input_frame: u64 = 0;
        if !start_from_empty {
            let prefill_blocks = prebuffer.div_ceil(BLOCK_FRAMES).max(2);
            for _ in 0..prefill_blocks {
                let blk = free_rx.try_recv().unwrap();
                publisher
                    .publish(next_input_frame, BLOCK_FRAMES, false, blk)
                    .unwrap();
                next_input_frame += BLOCK_FRAMES as u64;
            }
        }

        let tick_step = fpp0.min(fpp1) as u64;
        let host_rate = 1.0 + ppm * 1e-6;
        let mut host_accum: f64 = 0.0;
        let mut ts0: u64 = 0;
        let mut ts1: u64 = 0;
        let mut prev_frontier_net: Option<u64> = None;
        let mut prev_frontier_src: f64 = 0.0;
        let mut anchor_net: Option<u64> = None;
        let mut audio_started = false;
        let mut silence_after_start = 0u64;
        let mut prev_silence = metrics.silence_packets.load(Ordering::Relaxed);
        let mut ring0: Vec<(u64, i32)> = Vec::new();
        let mut ring1: Vec<(u64, i32)> = Vec::new();
        let mut compared_frames: u64 = 0;

        let mut now: u64 = 0;
        while now < total_frames {
            host_accum += (tick_step as f64) * host_rate;
            while host_accum + 1e-9 >= BLOCK_FRAMES as f64 {
                host_accum -= BLOCK_FRAMES as f64;
                let blk = free_rx.try_recv().expect("free pool must not exhaust");
                publisher
                    .publish(next_input_frame, BLOCK_FRAMES, false, blk)
                    .unwrap();
                next_input_frame += BLOCK_FRAMES as u64;
            }

            let order = if small_first { [1usize, 0] } else { [0, 1] };
            for flow_id in order {
                if flow_id == 0 {
                    while ts0 <= now {
                        assert!(
                            adapter
                                .prepare(0, ts0, fpp0, &map0, 3, &mut payload0)
                                .unwrap()
                        );
                        if let Some(fnet) = adapter.timeline_next_net {
                            if let Some(prev) = prev_frontier_net {
                                assert!(
                                    fnet >= prev,
                                    "timeline_next_net rewound from {prev} to {fnet}"
                                );
                                assert!(
                                    adapter.timeline_next_src >= prev_frontier_src,
                                    "timeline_next_src rewound"
                                );
                            }
                            prev_frontier_net = Some(fnet);
                            prev_frontier_src = adapter.timeline_next_src;
                            if anchor_net.is_none() {
                                anchor_net = adapter.anchor.map(|(n, _)| n);
                            }
                        }
                        let is_audio = payload0.iter().any(|&b| b != 0);
                        if is_audio {
                            for k in 0..fpp0 {
                                let s0 = decode_s24(&payload0[k * map0.len() * 3..]);
                                ring0.push((ts0 + k as u64, s0));
                            }
                        }
                        adapter.commit(0);
                        let cur_silence = metrics.silence_packets.load(Ordering::Relaxed);
                        if audio_started && cur_silence > prev_silence {
                            silence_after_start += cur_silence - prev_silence;
                        }
                        if is_audio {
                            audio_started = true;
                        }
                        prev_silence = cur_silence;
                        ts0 += fpp0 as u64;
                    }
                } else {
                    while ts1 <= now {
                        assert!(
                            adapter
                                .prepare(1, ts1, fpp1, &map1, 3, &mut payload1)
                                .unwrap()
                        );
                        if let Some(fnet) = adapter.timeline_next_net {
                            if let Some(prev) = prev_frontier_net {
                                assert!(
                                    fnet >= prev,
                                    "timeline_next_net rewound from {prev} to {fnet}"
                                );
                                assert!(
                                    adapter.timeline_next_src >= prev_frontier_src,
                                    "timeline_next_src rewound"
                                );
                            }
                            prev_frontier_net = Some(fnet);
                            prev_frontier_src = adapter.timeline_next_src;
                            if anchor_net.is_none() {
                                anchor_net = adapter.anchor.map(|(n, _)| n);
                            }
                        }
                        let is_audio = payload1.iter().any(|&b| b != 0);
                        if is_audio {
                            for k in 0..fpp1 {
                                let s1 = decode_s24(&payload1[k * map1.len() * 3..]);
                                ring1.push((ts1 + k as u64, s1));
                            }
                        }
                        adapter.commit(1);
                        let cur_silence = metrics.silence_packets.load(Ordering::Relaxed);
                        if audio_started && cur_silence > prev_silence {
                            silence_after_start += cur_silence - prev_silence;
                        }
                        if is_audio {
                            audio_started = true;
                        }
                        prev_silence = cur_silence;
                        ts1 += fpp1 as u64;
                    }
                }
            }

            // Compare all overlapping timestamps between flow 0 (ch 0) and flow 1 (ch 8).
            let mut i0 = 0usize;
            let mut i1 = 0usize;
            while i0 < ring0.len() && i1 < ring1.len() {
                let (t0, s0) = ring0[i0];
                let (t1, s1) = ring1[i1];
                if t0 == t1 {
                    assert_eq!(
                        s0, s1,
                        "inter-flow phase skew at net_ts={t0} for ({fpp0},{fpp1}) prebuffer={prebuffer} ppm={ppm} small_first={small_first}"
                    );
                    compared_frames += 1;
                    i0 += 1;
                    i1 += 1;
                } else if t0 < t1 {
                    i0 += 1;
                } else {
                    i1 += 1;
                }
            }
            if i0 > 0 {
                ring0.drain(..i0);
            }
            if i1 > 0 {
                ring1.drain(..i1);
            }

            now += tick_step;
        }

        assert!(audio_started);
        assert!(compared_frames > 0);
        if let (Some(anc), Some(fnet)) = (anchor_net, adapter.timeline_next_net) {
            assert_eq!(
                adapter.pi_integrated_frames,
                fnet - anc,
                "PI integrated duplicate or missing dt for ({fpp0},{fpp1}) ppm={ppm}"
            );
        }
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.underflows.load(Ordering::Acquire),
            0,
            "underflow for ({fpp0},{fpp1}) prebuffer={prebuffer} ppm={ppm} small_first={small_first}"
        );
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        if start_from_empty {
            assert_eq!(
                silence_after_start, 0,
                "silence after start for ({fpp0},{fpp1}) prebuffer={prebuffer} ppm={ppm}"
            );
        } else {
            assert_eq!(
                metrics.silence_packets.load(Ordering::Acquire),
                0,
                "silence packets for ({fpp0},{fpp1}) prebuffer={prebuffer} ppm={ppm}"
            );
        }

        // Verify clean EOF drain without hanging and with all pool blocks returned.
        publisher.tx.send(Message::Finish).unwrap();
        let mut drain_ticks = 0usize;
        while !metrics.drained.load(Ordering::Acquire) && drain_ticks < 4_000 {
            while ts0 <= now {
                assert!(
                    adapter
                        .prepare(0, ts0, fpp0, &map0, 3, &mut payload0)
                        .unwrap()
                );
                adapter.commit(0);
                ts0 += fpp0 as u64;
            }
            while ts1 <= now {
                assert!(
                    adapter
                        .prepare(1, ts1, fpp1, &map1, 3, &mut payload1)
                        .unwrap()
                );
                adapter.commit(1);
                ts1 += fpp1 as u64;
            }
            now += tick_step;
            drain_ticks += 1;
        }
        assert!(
            metrics.drained.load(Ordering::Acquire),
            "EOF failed to drain for ({fpp0},{fpp1}) ppm={ppm}"
        );
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE, "leaked recycled blocks on EOF drain");
    }

    #[test]
    fn mixed_fpp_phase_alignment_and_monotonic_timeline_across_drift() {
        for &(fpp0, fpp1) in &[(32usize, 16usize), (128, 16), (256, 16), (256, 32)] {
            for &ppm in &[0.0, 50.0, -50.0, 100.0, -100.0] {
                run_mixed_fpp_case(fpp0, fpp1, 960, ppm, 12, false, false);
                run_mixed_fpp_case(fpp0, fpp1, 960, ppm, 12, true, false);
            }
        }
    }

    #[test]
    fn mixed_fpp_low_prebuffer_128_zero_underflows_under_negative_drift() {
        for &(fpp0, fpp1) in &[(32usize, 16usize), (128, 16), (256, 16), (256, 32)] {
            for &ppm in &[-50.0, -100.0] {
                run_mixed_fpp_case(fpp0, fpp1, 128, ppm, 15, false, true);
                run_mixed_fpp_case(fpp0, fpp1, 128, ppm, 15, true, true);
            }
        }
    }

    #[test]
    fn mixed_fpp_extreme_ratio_256_to_2_preserves_history_and_alignment() {
        for &ppm in &[-100.0, 100.0] {
            run_mixed_fpp_case(256, 2, 960, ppm, 5, true, false);
        }
    }

    #[test]
    fn mixed_fpp_retry_after_send_failure_and_clean_eof_drain() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP0: usize = 64;
        const FPP1: usize = 16;
        const POOL_SIZE: usize = 32;
        let map0: [Option<usize>; 8] = std::array::from_fn(Some);
        let map1: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, 32, 960, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            let mut data = vec![0.0f32; BLOCK_FRAMES * CHANNELS];
            for f in 0..BLOCK_FRAMES {
                let s = (2.0 * std::f64::consts::PI * 1000.0 * (f as f64) / 48_000.0).sin() as f32
                    * 0.5;
                for c in 0..CHANNELS {
                    data[f * CHANNELS + c] = s;
                }
            }
            free_tx
                .send(Box::new(Block {
                    channels: CHANNELS,
                    data,
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }

        let mut p0_a = vec![0u8; FPP0 * map0.len() * 3];
        let mut p0_b = vec![0u8; FPP0 * map0.len() * 3];
        let mut p1_a = vec![0u8; FPP1 * map1.len() * 3];
        let mut p1_b = vec![0u8; FPP1 * map1.len() * 3];

        adapter.prepare(0, 0, FPP0, &map0, 3, &mut p0_a).unwrap();
        adapter.prepare(1, 0, FPP1, &map1, 3, &mut p1_a).unwrap();

        let mut next_in = 0u64;
        for _ in 0..4 {
            publisher
                .publish(next_in, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
                .unwrap();
            next_in += BLOCK_FRAMES as u64;
        }

        let mut ts0 = 0u64;
        let mut ts1 = 0u64;
        for step in 0..30u64 {
            if step % 8 == 0
                && let Ok(blk) = free_rx.try_recv()
            {
                publisher
                    .publish(next_in, BLOCK_FRAMES, false, blk)
                    .unwrap();
                next_in += BLOCK_FRAMES as u64;
            }
            // Flow 1 advances 16 frames, then retries the same packet before commit.
            adapter.prepare(1, ts1, FPP1, &map1, 3, &mut p1_a).unwrap();
            let frontier_net = adapter.timeline_next_net;
            let frontier_src = adapter.timeline_next_src;
            let pi_frames = adapter.pi_integrated_frames;
            adapter.prepare(1, ts1, FPP1, &map1, 3, &mut p1_b).unwrap();
            assert_eq!(p1_a, p1_b, "flow 1 retry payload diverged");
            assert_eq!(adapter.timeline_next_net, frontier_net);
            assert_eq!(adapter.timeline_next_src, frontier_src);
            assert_eq!(adapter.pi_integrated_frames, pi_frames);
            adapter.commit(1);
            ts1 += FPP1 as u64;

            // Every 4th small packet, Flow 0 prepares a 64-frame packet (straddling frontier),
            // retries it before commit, and verifies no double PI stepping or frontier advance.
            if ts0 + FPP0 as u64 <= ts1 + FPP0 as u64 && step % 4 == 0 {
                adapter.prepare(0, ts0, FPP0, &map0, 3, &mut p0_a).unwrap();
                let fnet = adapter.timeline_next_net;
                let fsrc = adapter.timeline_next_src;
                let pif = adapter.pi_integrated_frames;
                adapter.prepare(0, ts0, FPP0, &map0, 3, &mut p0_b).unwrap();
                assert_eq!(p0_a, p0_b, "flow 0 retry payload diverged");
                assert_eq!(adapter.timeline_next_net, fnet);
                assert_eq!(adapter.timeline_next_src, fsrc);
                assert_eq!(adapter.pi_integrated_frames, pif);
                adapter.commit(0);
                ts0 += FPP0 as u64;
            }
        }

        // Clean EOF drain across both mixed-FPP flows.
        publisher.tx.send(Message::Finish).unwrap();
        let mut guard = 0usize;
        while !metrics.drained.load(Ordering::Acquire) && guard < 1_000 {
            adapter.prepare(0, ts0, FPP0, &map0, 3, &mut p0_a).unwrap();
            adapter.commit(0);
            ts0 += FPP0 as u64;
            for _ in 0..(FPP0 / FPP1) {
                adapter.prepare(1, ts1, FPP1, &map1, 3, &mut p1_a).unwrap();
                adapter.commit(1);
                ts1 += FPP1 as u64;
            }
            guard += 1;
        }
        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn mixed_fpp_late_joining_flow_locks_without_rewinding_frontier() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP0: usize = 32;
        const FPP1: usize = 16;
        const POOL_SIZE: usize = 32;
        let map0: [Option<usize>; 8] = std::array::from_fn(Some);
        let map1: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, 32, 960, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            let mut data = vec![0.0f32; BLOCK_FRAMES * CHANNELS];
            for f in 0..BLOCK_FRAMES {
                let s = (2.0 * std::f64::consts::PI * 1000.0 * (f as f64) / 48_000.0).sin() as f32
                    * 0.5;
                for c in 0..CHANNELS {
                    data[f * CHANNELS + c] = s;
                }
            }
            free_tx
                .send(Box::new(Block {
                    channels: CHANNELS,
                    data,
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }

        let mut payload0 = vec![0u8; FPP0 * map0.len() * 3];
        let mut payload1 = vec![0u8; FPP1 * map1.len() * 3];
        adapter
            .prepare(0, 0, FPP0, &map0, 3, &mut payload0)
            .unwrap();
        let mut next_in = 0u64;
        for _ in 0..3 {
            publisher
                .publish(next_in, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
                .unwrap();
            next_in += BLOCK_FRAMES as u64;
        }

        // Run flow 0 alone under +100 ppm drift for 2 seconds so ASRC is actively engaged.
        let host_rate = 1.0 + 100e-6;
        let mut host_accum = 0.0f64;
        let mut ts0 = 0u64;
        for _ in 0..3_000 {
            host_accum += (FPP0 as f64) * host_rate;
            while host_accum + 1e-9 >= BLOCK_FRAMES as f64 {
                host_accum -= BLOCK_FRAMES as f64;
                publisher
                    .publish(next_in, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
                    .unwrap();
                next_in += BLOCK_FRAMES as u64;
            }
            adapter
                .prepare(0, ts0, FPP0, &map0, 3, &mut payload0)
                .unwrap();
            adapter.commit(0);
            ts0 += FPP0 as u64;
        }
        assert!((adapter.asrc_ratio - 1.0).abs() > 0.0);

        // Late-join flow 1 (FPP=16) at current network timestamp ts0.
        let mut ts1 = ts0;
        let mut prev_frontier_net = adapter.timeline_next_net.unwrap();
        let mut prev_frontier_src = adapter.timeline_next_src;
        let mut flow1_started = false;
        let mut aligned_frames = 0u64;

        for _ in 0..200 {
            host_accum += (FPP0 as f64) * host_rate;
            while host_accum + 1e-9 >= BLOCK_FRAMES as f64 {
                host_accum -= BLOCK_FRAMES as f64;
                publisher
                    .publish(next_in, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
                    .unwrap();
                next_in += BLOCK_FRAMES as u64;
            }
            adapter
                .prepare(0, ts0, FPP0, &map0, 3, &mut payload0)
                .unwrap();
            let fnet = adapter.timeline_next_net.unwrap();
            assert!(fnet >= prev_frontier_net);
            assert!(adapter.timeline_next_src >= prev_frontier_src);
            prev_frontier_net = fnet;
            prev_frontier_src = adapter.timeline_next_src;
            adapter.commit(0);

            for sub in 0..(FPP0 / FPP1) {
                adapter
                    .prepare(1, ts1, FPP1, &map1, 3, &mut payload1)
                    .unwrap();
                let fnet1 = adapter.timeline_next_net.unwrap();
                assert!(
                    fnet1 >= prev_frontier_net,
                    "late-joining flow rewound frontier"
                );
                assert!(adapter.timeline_next_src >= prev_frontier_src);
                prev_frontier_net = fnet1;
                prev_frontier_src = adapter.timeline_next_src;
                if adapter.flows[1].as_ref().unwrap().started {
                    flow1_started = true;
                    for k in 0..FPP1 {
                        let s0 = decode_s24(&payload0[(sub * FPP1 + k) * map0.len() * 3..]);
                        let s1 = decode_s24(&payload1[k * map1.len() * 3..]);
                        assert_eq!(s0, s1, "late-joining flow phase mismatch");
                        aligned_frames += 1;
                    }
                }
                adapter.commit(1);
                ts1 += FPP1 as u64;
            }
            ts0 += FPP0 as u64;
        }
        assert!(flow1_started);
        assert!(aligned_frames > 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
    }

    #[test]
    fn coalesced_unity_segment_straddling_eviction_retains_valid_suffix() {
        const CHANNELS: usize = 12;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 48;
        const FPP: usize = 48;
        const BLOCK_FRAMES: usize = 480;

        let map_a: [Option<usize>; 4] = [Some(0), Some(1), Some(2), Some(3)];
        let map_b: [Option<usize>; 4] = [Some(4), Some(5), Some(6), Some(7)];
        let map_c: [Option<usize>; 4] = [Some(8), Some(9), Some(10), Some(11)];

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (recycle_tx, _recycle_rx) = sync_channel(8);

        let make_block = |val: f32| {
            Box::new(Block {
                channels: CHANNELS,
                data: vec![val; BLOCK_FRAMES * CHANNELS],
                recycle: recycle_tx.clone(),
            })
        };

        let mut payload_a = vec![0u8; FPP * map_a.len() * 3];
        let mut payload_b = vec![0u8; FPP * map_b.len() * 3];
        let mut payload_c = vec![0u8; FPP * map_c.len() * 3];

        // Register flows A, B, and C at ts = 0 and leave C stalled.
        assert!(
            adapter
                .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
                .unwrap()
        );
        adapter.commit(0);
        assert!(
            adapter
                .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
                .unwrap()
        );
        adapter.commit(1);
        assert!(
            adapter
                .prepare(2, 0, FPP, &map_c, 3, &mut payload_c)
                .unwrap()
        );
        adapter.commit(2);

        // Enqueue block 0 (frames 0..480) and alternate A/B prepare+commit across ts 48..=480.
        publisher
            .publish(0, BLOCK_FRAMES, false, make_block(0.1))
            .unwrap();
        for step in 1..=10u64 {
            let ts = step * FPP as u64;
            assert!(
                adapter
                    .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
                    .unwrap()
            );
            adapter.commit(0);
            assert!(
                adapter
                    .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                    .unwrap()
            );
            adapter.commit(1);
        }

        // Enqueue block 480 (frames 480..960), then advance A at ts = 528.
        publisher
            .publish(BLOCK_FRAMES as u64, BLOCK_FRAMES, false, make_block(0.2))
            .unwrap();
        assert!(
            adapter
                .prepare(0, 528, FPP, &map_a, 3, &mut payload_a)
                .unwrap()
        );
        adapter.commit(0);
        assert_eq!(&payload_a[0..3], &[25, 153, 154]);

        // Enqueue block 960 (frames 960..1440), evicting block 0 because stalled flow C pins it.
        publisher
            .publish(
                (BLOCK_FRAMES * 2) as u64,
                BLOCK_FRAMES,
                false,
                make_block(0.3),
            )
            .unwrap();

        // Now run B at ts = 528: the valid suffix [528..576) -> src [480..528) must be retained.
        assert!(
            adapter
                .prepare(1, 528, FPP, &map_b, 3, &mut payload_b)
                .unwrap()
        );
        adapter.commit(1);

        assert_eq!(&payload_b[0..3], &[25, 153, 154]);
        assert_eq!(payload_a, payload_b);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
    }

    fn make_frame_indexed_block(
        base_frame: u64,
        frames: usize,
        channels: usize,
        recycle: &SyncSender<Box<Block>>,
    ) -> Box<Block> {
        let mut data = vec![0.0f32; frames * channels];
        for f in 0..frames {
            // Unique monotonic sample per frame in (0.01, 0.99), identical across all channels
            // so even a 1-frame inter-flow skew causes a bit-level mismatch between flows.
            let sample = 0.01 + (((base_frame + f as u64) % 9000) as f32) * 1e-4;
            for c in 0..channels {
                data[f * channels + c] = sample;
            }
        }
        Box::new(Block {
            channels,
            data,
            recycle: recycle.clone(),
        })
    }

    fn assert_flows_aligned(payload0: &[u8], ch0: usize, payload1: &[u8], ch1: usize, fpp: usize) {
        for frame_idx in 0..fpp {
            let s0 = decode_s24(&payload0[frame_idx * ch0 * 3..]);
            let s1 = decode_s24(&payload1[frame_idx * ch1 * 3..]);
            assert_eq!(s0, s1, "inter-flow skew at frame {frame_idx}: {s0} != {s1}");
        }
    }

    fn run_sequential_mid_round_overflow_case(overflow_ts: u64) {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 96;
        const POOL_SIZE: usize = 8;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    0,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register both flows at ts=0 (silence).
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);
        let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

        let mut next_in = 0u64;
        let mut push_next = |pub_: &Publisher, free_rx: &Receiver<Box<Block>>| {
            let mut blk = free_rx.try_recv().expect("free pool must not exhaust");
            for f in 0..BLOCK_FRAMES {
                let sample = 0.01 + (((next_in + f as u64) % 9000) as f32) * 1e-4;
                for c in 0..CHANNELS {
                    blk.data[f * CHANNELS + c] = sample;
                }
            }
            pub_.publish(next_in, BLOCK_FRAMES, false, blk).unwrap();
            next_in += BLOCK_FRAMES as u64;
        };

        // Fill Source to capacity (2 blocks = 960 frames).
        push_next(&publisher, &free_rx);
        push_next(&publisher, &free_rx);
        adapter.poll();
        assert!(adapter.source.is_full());

        let mut ts = FPP as u64; // 48
        while ts <= overflow_ts + (FPP as u64) * 4 {
            // Keep Source full right before the target overflow round.
            while !adapter.source.is_full() {
                push_next(&publisher, &free_rx);
                adapter.poll();
            }

            // Flow 0 prepares and commits sequentially.
            adapter
                .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            assert!(
                payload_a.iter().any(|&b| b != 0),
                "flow 0 silence at ts={ts}"
            );
            adapter.commit(0);

            if ts == overflow_ts {
                // Inject an overflowing block mid-round between Flow 0 commit and Flow 1 prepare.
                push_next(&publisher, &free_rx);
            }

            // Flow 1 prepares and commits for the same timestamp.
            adapter
                .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            assert!(
                payload_b.iter().any(|&b| b != 0),
                "flow 1 silence at ts={ts}"
            );
            assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
            adapter.commit(1);

            ts += FPP as u64;
        }

        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            initial_silence
        );
        assert!(metrics.overflows.load(Ordering::Acquire) >= 1);

        // Drain and verify zero block leaks.
        publisher.tx.send(Message::Finish).unwrap();
        for _ in 0..100 {
            if metrics.drained.load(Ordering::Acquire) {
                break;
            }
            adapter
                .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            adapter.commit(1);
            ts += FPP as u64;
        }
        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE, "leaked recycled blocks");
    }

    #[test]
    fn sequential_overflow_at_block_boundary_preserves_inter_flow_alignment() {
        // Case A1: ts=528 is a 480-frame block boundary after startup at ts=48.
        run_sequential_mid_round_overflow_case(528);
    }

    #[test]
    fn sequential_overflow_mid_block_preserves_inter_flow_alignment() {
        // Case A2: ts=96 is mid-block inside block 0 [0..480).
        run_sequential_mid_round_overflow_case(96);
    }

    #[test]
    fn startup_overflow_between_flows_keeps_flows_aligned_without_silence_split() {
        // Case A3: ts=48 startup overflow between Flow 0 and Flow 1.
        run_sequential_mid_round_overflow_case(48);
    }

    #[test]
    fn batched_prepare_overflow_preserves_commits_and_zero_clock_jumps() {
        // Case B: prepare(0) -> overflow -> prepare(1) -> commit(0) -> commit(1).
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 96;
        const POOL_SIZE: usize = 8;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for i in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    (i * BLOCK_FRAMES) as u64,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register flows at ts=0.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(0);
        adapter.commit(1);
        let baseline_sent = metrics.sent.load(Ordering::Relaxed);
        let baseline_silence = metrics.silence_packets.load(Ordering::Relaxed);

        // Fill Source to capacity (2 blocks).
        publisher
            .publish(0, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
            .unwrap();
        publisher
            .publish(
                BLOCK_FRAMES as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter.poll();
        assert!(adapter.source.is_full());

        // Batched round at ts=48: prepare(0) -> overflow -> prepare(1) -> commit(0) -> commit(1).
        adapter
            .prepare(0, 48, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        publisher
            .publish(
                (2 * BLOCK_FRAMES) as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter
            .prepare(1, 48, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
        adapter.commit(0);
        adapter.commit(1);

        assert_eq!(metrics.sent.load(Ordering::Relaxed), baseline_sent + 2);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            baseline_silence
        );
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);

        // Next round at ts=96 must continue with 0 clock jumps, 0 silence, and 0-frame skew.
        adapter
            .prepare(0, 96, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter
            .prepare(1, 96, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        assert!(payload_a.iter().any(|&b| b != 0));
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
        adapter.commit(0);
        adapter.commit(1);

        assert_eq!(metrics.sent.load(Ordering::Relaxed), baseline_sent + 4);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            baseline_silence
        );
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        adapter.remove(0);
        adapter.remove(1);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn catchup_burst_a48_a96_b48_preserves_alignment_without_premature_eviction() {
        // Multi-flow catch-up ordering: A48 -> overflow -> A96 -> B48 -> B96.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 96;
        const POOL_SIZE: usize = 8;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for i in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    (i * BLOCK_FRAMES) as u64,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a48 = vec![0u8; FPP * 8 * 3];
        let mut payload_a96 = vec![0u8; FPP * 8 * 3];
        let mut payload_b48 = vec![0u8; FPP * 4 * 3];
        let mut payload_b96 = vec![0u8; FPP * 4 * 3];

        // Register both flows at ts=0.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a48)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b48)
            .unwrap();
        adapter.commit(1);
        let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

        // Enqueue two 480-frame blocks (fills Source to capacity=2).
        publisher
            .publish(0, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
            .unwrap();
        publisher
            .publish(
                BLOCK_FRAMES as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter.poll();
        assert!(adapter.source.is_full());

        // Commit A48.
        adapter
            .prepare(0, 48, FPP, &map_a, 3, &mut payload_a48)
            .unwrap();
        assert!(payload_a48.iter().any(|&b| b != 0));
        adapter.commit(0);

        // Enqueue a third block while Flow 1 has not yet run B48.
        publisher
            .publish(
                (2 * BLOCK_FRAMES) as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();

        // Run A96 before B48: block 0 must remain preserved (no premature eviction).
        adapter
            .prepare(0, 96, FPP, &map_a, 3, &mut payload_a96)
            .unwrap();
        assert!(payload_a96.iter().any(|&b| b != 0));
        adapter.commit(0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);

        // Run B48: must see exact same audio frames as A48 (not silence) and keep block 0 for B96.
        adapter
            .prepare(1, 48, FPP, &map_b, 3, &mut payload_b48)
            .unwrap();
        assert!(payload_b48.iter().any(|&b| b != 0));
        assert_flows_aligned(&payload_a48, 8, &payload_b48, 4, FPP);
        adapter.commit(1);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);

        // Run B96: must see exact same audio frames as A96, then flush deferred eviction on commit.
        adapter
            .prepare(1, 96, FPP, &map_b, 3, &mut payload_b96)
            .unwrap();
        assert!(payload_b96.iter().any(|&b| b != 0));
        assert_flows_aligned(&payload_a96, 8, &payload_b96, 4, FPP);
        adapter.commit(1);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);

        // Subsequent round at ts=144 stays aligned with zero clock jumps or extra silence.
        adapter
            .prepare(0, 144, FPP, &map_a, 3, &mut payload_a48)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 144, FPP, &map_b, 3, &mut payload_b48)
            .unwrap();
        assert!(payload_b48.iter().any(|&b| b != 0));
        assert_flows_aligned(&payload_a48, 8, &payload_b48, 4, FPP);
        adapter.commit(1);

        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            initial_silence
        );

        adapter.remove(0);
        adapter.remove(1);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn stalled_or_removed_flow_releases_round_protection_within_catchup_window() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 96;
        const POOL_SIZE: usize = 8;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for i in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    (i * BLOCK_FRAMES) as u64,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register flows at ts=0.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);

        // Fill Source to capacity (2 blocks).
        publisher
            .publish(0, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
            .unwrap();
        publisher
            .publish(
                BLOCK_FRAMES as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter.poll();

        // Simulate failed UDP send on Flow 0 at ts=48 (prepare without commit), while Flow 1 commits.
        adapter
            .prepare(0, 48, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter
            .prepare(1, 48, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);

        // Overflow arrives while Flow 0 is stalled/uncommitted: poll() defers eviction during round 48.
        publisher
            .publish(
                (2 * BLOCK_FRAMES) as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);

        // Advancing Flow 1 within MAX_CATCHUP_LAG_FRAMES keeps round 48 protected.
        let mut ts = 96u64;
        while ts - 48 <= MAX_CATCHUP_LAG_FRAMES {
            adapter
                .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            adapter.commit(1);
            ts += FPP as u64;
        }

        // Once Flow 1 advances past MAX_CATCHUP_LAG_FRAMES, stale round 48 releases and eviction runs.
        adapter
            .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        adapter.commit(1);
        ts += FPP as u64;

        // Now verify remove() immediately releases round protection when Flow 0 is removed mid-round.
        // Re-sync Flow 0 at `ts`, start the next round on Flow 1, inject overflow, then remove Flow 0.
        adapter
            .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);
        ts += FPP as u64;
        // Both flows are now aligned at `ts`. Start that round on Flow 1 only.
        adapter
            .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);
        publisher
            .publish(
                (3 * BLOCK_FRAMES) as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter.poll();
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);

        // Removing lagging Flow 0 immediately releases the active round and drains deferred eviction.
        adapter.remove(0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 2);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        adapter.remove(1);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn round_boundary_eviction_reanchors_for_unstarted_late_flow() {
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 48;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 96;
        const POOL_SIZE: usize = 6;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for i in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    (i * BLOCK_FRAMES) as u64,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register Flow 0 at ts=0 and Flow 1 at ts=0.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);

        // Start Flow 0 at ts=48 with Source full (blocks 0 and 1).
        publisher
            .publish(0, BLOCK_FRAMES, false, free_rx.try_recv().unwrap())
            .unwrap();
        publisher
            .publish(
                BLOCK_FRAMES as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter
            .prepare(0, 48, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        assert_eq!(adapter.anchor, Some((48, 0)));

        // Advance Flow 0 past MAX_CATCHUP_LAG_FRAMES while Flow 1 is absent, forcing eviction.
        publisher
            .publish(
                (2 * BLOCK_FRAMES) as u64,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        let mut evict_ts = 96u64;
        while evict_ts - 48 <= MAX_CATCHUP_LAG_FRAMES {
            adapter
                .prepare(0, evict_ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            evict_ts += FPP as u64;
        }
        adapter
            .prepare(0, evict_ts, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        assert_eq!(adapter.anchor, Some((evict_ts, BLOCK_FRAMES as u64)));
        adapter.commit(0);

        // Unstarted Flow 1 steps sequentially from ts=48 up to `evict_ts` (< post-eviction anchor):
        // every packet before `evict_ts` must emit silence, not seek < oldest.
        let mut late_ts = 48u64;
        while late_ts < evict_ts {
            payload_b.fill(0xff);
            adapter
                .prepare(1, late_ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            assert!(payload_b.iter().all(|&b| b == 0));
            adapter.commit(1);
            late_ts += FPP as u64;
        }

        // Unstarted Flow 1 arrives at `evict_ts` (== post-eviction anchor): must lock onto (evict_ts, oldest)
        // and match Flow 0's `evict_ts` payload bit-for-bit.
        adapter
            .prepare(1, evict_ts, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        assert!(payload_b.iter().any(|&b| b != 0));
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
        adapter.commit(1);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        adapter.remove(0);
        adapter.remove(1);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn finish_at_queue_head_with_full_source_delivers_final_partial_packet_without_underflow() {
        // Short-start tail regression (48 + 12 frames) under both tight queue (capacity=2)
        // and production adapter depth (capacity=32): A(ts48, FPP48) and B(ts0, FPP96) ->
        // both next at ts96. Commit A96 (48 valid frames), send Finish, then B96 (60 valid
        // + 36 zero-padded frames) and A144 (12 valid + 36 zero-padded frames).
        // A must NOT lose the first 48 frames (60 valid frames on both A and B).
        const CHANNELS: usize = 12;
        const PREBUFFER: usize = 48;
        const FPP_A: usize = 48;
        const FPP_B: usize = 96;

        for &capacity in &[2usize, 32usize] {
            let (tx, rx) = sync_channel(8);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let mut adapter =
                Adapter::new(CHANNELS, capacity, PREBUFFER, rx, metrics.clone()).unwrap();
            let (free_tx, free_rx) = sync_channel(4);

            let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
            let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
            let mut payload_a = vec![0u8; FPP_A * 8 * 3];
            let mut payload_b = vec![0u8; FPP_B * 4 * 3];

            // Register A(ts=48, FPP=48) and B(ts=0, FPP=96) so both have next_ts=96.
            adapter
                .prepare(0, 48, FPP_A, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, 0, FPP_B, &map_b, 3, &mut payload_b)
                .unwrap();
            adapter.commit(1);
            let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

            // Publish 48 frames + 12-frame tail (fills capacity=2).
            publisher
                .publish(
                    0,
                    48,
                    false,
                    make_frame_indexed_block(0, 48, CHANNELS, &free_tx),
                )
                .unwrap();
            publisher
                .publish(
                    48,
                    12,
                    true,
                    make_frame_indexed_block(48, 12, CHANNELS, &free_tx),
                )
                .unwrap();

            // Commit A96: must start and deliver frames 0..48 (not emit silence).
            adapter
                .prepare(0, 96, FPP_A, &map_a, 3, &mut payload_a)
                .unwrap();
            for frame_idx in 0..FPP_A {
                let sample = decode_s24(&payload_a[frame_idx * 8 * 3..]);
                assert!(
                    sample > 0,
                    "capacity={capacity}: expected non-zero audio in A96 at frame {frame_idx}, got {sample}"
                );
            }
            adapter.commit(0);
            if capacity == 2 {
                assert!(adapter.source.is_full());
            }

            // Send only Finish (no overflowing data block ahead of it).
            publisher.tx.send(Message::Finish).unwrap();

            // B96 must see Finish immediately and deliver 60 valid frames + 36 zero-padded frames.
            payload_b.fill(0xff);
            adapter
                .prepare(1, 96, FPP_B, &map_b, 3, &mut payload_b)
                .unwrap();
            assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
            assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP_A);
            for frame_idx in 48..60 {
                let sample = decode_s24(&payload_b[frame_idx * 4 * 3..]);
                assert!(
                    sample > 0,
                    "capacity={capacity}: expected non-zero tail audio in B96 at frame {frame_idx}, got {sample}"
                );
            }
            assert!(
                payload_b[60 * 4 * 3..].iter().all(|&b| b == 0),
                "capacity={capacity}: expected zero padding after frame 60"
            );
            adapter.commit(1);
            assert_eq!(
                metrics.silence_packets.load(Ordering::Relaxed),
                initial_silence
            );

            // A144 delivers the remaining 12-frame tail + 36 zero-padded frames (60 total valid).
            let mut payload_a144 = vec![0xffu8; FPP_A * 8 * 3];
            adapter
                .prepare(0, 144, FPP_A, &map_a, 3, &mut payload_a144)
                .unwrap();
            for frame_idx in 0..12 {
                let sa = decode_s24(&payload_a144[frame_idx * 8 * 3..]);
                let sb = decode_s24(&payload_b[(48 + frame_idx) * 4 * 3..]);
                assert_eq!(
                    sa,
                    sb,
                    "capacity={capacity}: tail mismatch at frame {}",
                    48 + frame_idx
                );
            }
            assert!(payload_a144[12 * 8 * 3..].iter().all(|&b| b == 0));
            adapter.commit(0);

            assert!(metrics.drained.load(Ordering::Acquire));
            assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
            let mut returned = 0usize;
            while free_rx.try_recv().is_ok() {
                returned += 1;
            }
            assert_eq!(returned, 2);
        }
    }

    #[test]
    fn finish_at_queue_head_steady_state_with_full_source_delivers_final_partial_packet_without_underflow()
     {
        // Steady-state tail regression (144 + 12 frames, capacity=2, prebuffer=48):
        // A(ts48, FPP48) and B(ts0, FPP96) -> both next at ts96. Commit A96, B96, A144,
        // then A192, Finish, B192, A240; B192 must deliver 60 valid + 36 zero-padded frames
        // with 0 underflows, 0 evictions, and clean 2-block reclamation.
        const CHANNELS: usize = 12;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 48;
        const FPP_A: usize = 48;
        const FPP_B: usize = 96;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(4);

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP_A * 8 * 3];
        let mut payload_b = vec![0u8; FPP_B * 4 * 3];

        // Register A(ts=48, FPP=48) and B(ts=0, FPP=96) so both have next_ts=96.
        adapter
            .prepare(0, 48, FPP_A, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP_B, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);
        let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

        // Publish 144 frames and a 12-frame tail (fills capacity=2).
        publisher
            .publish(
                0,
                144,
                false,
                make_frame_indexed_block(0, 144, CHANNELS, &free_tx),
            )
            .unwrap();
        publisher
            .publish(
                144,
                12,
                true,
                make_frame_indexed_block(144, 12, CHANNELS, &free_tx),
            )
            .unwrap();

        // Advance both flows to frame 96 (A96, B96, A144) while keeping block 0 pinned.
        adapter
            .prepare(0, 96, FPP_A, &map_a, 3, &mut payload_a)
            .unwrap();
        assert!(payload_a.iter().any(|&b| b != 0));
        adapter.commit(0);
        adapter
            .prepare(1, 96, FPP_B, &map_b, 3, &mut payload_b)
            .unwrap();
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP_A);
        adapter.commit(1);
        adapter
            .prepare(0, 144, FPP_A, &map_a, 3, &mut payload_a)
            .unwrap();
        assert_flows_aligned(&payload_a, 8, &payload_b[FPP_A * 4 * 3..], 4, FPP_A);
        adapter.commit(0);
        assert!(adapter.source.is_full());

        // Commit A192: source is still full (2 blocks) and round 192 is active waiting for B192.
        adapter
            .prepare(0, 192, FPP_A, &map_a, 3, &mut payload_a)
            .unwrap();
        assert!(payload_a.iter().any(|&b| b != 0));
        adapter.commit(0);
        assert!(adapter.source.is_full());

        // Send only Finish (no overflowing data block ahead of it).
        publisher.tx.send(Message::Finish).unwrap();

        // B192 must see Finish immediately and deliver 60 frames + 36 zero-padded frames with 0 underflows.
        payload_b.fill(0xff);
        adapter
            .prepare(1, 192, FPP_B, &map_b, 3, &mut payload_b)
            .unwrap();
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP_A);
        for frame_idx in 48..60 {
            let sample = decode_s24(&payload_b[frame_idx * 4 * 3..]);
            assert!(
                sample > 0,
                "expected non-zero tail audio at frame {frame_idx}, got {sample}"
            );
        }
        assert!(
            payload_b[60 * 4 * 3..].iter().all(|&b| b == 0),
            "expected zero padding after frame 60"
        );
        adapter.commit(1);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            initial_silence
        );

        // A240 delivers the remaining 12-frame tail + 36 zero-padded frames and drains cleanly.
        let mut payload_a240 = vec![0xffu8; FPP_A * 8 * 3];
        adapter
            .prepare(0, 240, FPP_A, &map_a, 3, &mut payload_a240)
            .unwrap();
        for frame_idx in 0..12 {
            let sa = decode_s24(&payload_a240[frame_idx * 8 * 3..]);
            let sb = decode_s24(&payload_b[(48 + frame_idx) * 4 * 3..]);
            assert_eq!(sa, sb, "tail mismatch at frame {}", 48 + frame_idx);
        }
        assert!(payload_a240[12 * 8 * 3..].iter().all(|&b| b == 0));
        adapter.commit(0);

        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, 2);
    }

    #[test]
    fn continuous_small_pool_mixed_fpp_delivers_all_frames_without_underflow() {
        // Production small-pool regression: n=48, prebuffer=48, source pool capacity=2 (3 blocks = 144 frames),
        // actual adapter depth=32, flows A (FPP=48) and B (FPP=96). For 25 timestamp-ordered rounds,
        // refill every recycled block. Both flows must deliver 2400/2400 frames with 0 underflows.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 48;
        const PREBUFFER: usize = 48;
        const POOL_BLOCKS: usize = 3; // source pool capacity=2 -> capacity + 1 = 3 blocks (144 frames)
        const ADAPTER_DEPTH: usize = 32;
        const FPP_A: usize = 48;
        const FPP_B: usize = 96;
        const ROUNDS: usize = 25;

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        for &b_first in &[false, true] {
            let (tx, rx) = sync_channel(ADAPTER_DEPTH);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let mut adapter =
                Adapter::new(CHANNELS, ADAPTER_DEPTH, PREBUFFER, rx, metrics.clone()).unwrap();
            let (free_tx, free_rx) = sync_channel(POOL_BLOCKS);

            let mut payload_a = vec![0u8; FPP_A * 8 * 3];
            let mut payload_b = vec![0u8; FPP_B * 4 * 3];

            // Register A(FPP=48) and B(FPP=96) before audio starts, aligned at next_ts=96.
            adapter
                .prepare(0, 48, FPP_A, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, 0, FPP_B, &map_b, 3, &mut payload_b)
                .unwrap();
            adapter.commit(1);
            let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

            // Seed all 3 blocks in the small producer pool (144 frames total).
            let mut next_in = 0u64;
            for _ in 0..POOL_BLOCKS {
                publisher
                    .publish(
                        next_in,
                        BLOCK_FRAMES,
                        false,
                        make_frame_indexed_block(next_in, BLOCK_FRAMES, CHANNELS, &free_tx),
                    )
                    .unwrap();
                next_in += BLOCK_FRAMES as u64;
            }

            let refill_recycled = |next_in: &mut u64| {
                while let Ok(mut blk) = free_rx.try_recv() {
                    let base = *next_in;
                    for f in 0..BLOCK_FRAMES {
                        let sample = ((((base as usize + f) % 1000) + 1) as f32) / 1024.0;
                        for c in 0..CHANNELS {
                            blk.data[f * CHANNELS + c] = sample;
                        }
                    }
                    publisher.publish(base, BLOCK_FRAMES, false, blk).unwrap();
                    *next_in += BLOCK_FRAMES as u64;
                }
            };

            let mut delivered_a = 0usize;
            let mut delivered_b = 0usize;
            let mut ts = 96u64;
            let mut payload_a_first = vec![0u8; FPP_A * 8 * 3];
            let mut payload_a_second = vec![0u8; FPP_A * 8 * 3];

            for round in 0..ROUNDS {
                if b_first {
                    adapter
                        .prepare(1, ts, FPP_B, &map_b, 3, &mut payload_b)
                        .unwrap();
                    adapter.commit(1);
                    refill_recycled(&mut next_in);

                    adapter
                        .prepare(0, ts, FPP_A, &map_a, 3, &mut payload_a_first)
                        .unwrap();
                    adapter.commit(0);
                    refill_recycled(&mut next_in);

                    adapter
                        .prepare(
                            0,
                            ts + FPP_A as u64,
                            FPP_A,
                            &map_a,
                            3,
                            &mut payload_a_second,
                        )
                        .unwrap();
                    adapter.commit(0);
                    refill_recycled(&mut next_in);
                } else {
                    adapter
                        .prepare(0, ts, FPP_A, &map_a, 3, &mut payload_a_first)
                        .unwrap();
                    adapter.commit(0);
                    refill_recycled(&mut next_in);

                    adapter
                        .prepare(1, ts, FPP_B, &map_b, 3, &mut payload_b)
                        .unwrap();
                    adapter.commit(1);
                    refill_recycled(&mut next_in);

                    adapter
                        .prepare(
                            0,
                            ts + FPP_A as u64,
                            FPP_A,
                            &map_a,
                            3,
                            &mut payload_a_second,
                        )
                        .unwrap();
                    adapter.commit(0);
                    refill_recycled(&mut next_in);
                }

                if payload_a_first.iter().any(|&b| b != 0) {
                    delivered_a += FPP_A;
                }
                if payload_a_second.iter().any(|&b| b != 0) {
                    delivered_a += FPP_A;
                }
                if payload_b.iter().any(|&b| b != 0) {
                    delivered_b += FPP_B;
                }

                assert_flows_aligned(&payload_a_first, 8, &payload_b, 4, FPP_A);
                assert_flows_aligned(&payload_a_second, 8, &payload_b[FPP_A * 4 * 3..], 4, FPP_A);
                assert_eq!(
                    metrics.underflows.load(Ordering::Acquire),
                    0,
                    "b_first={b_first} underflow at round {round}"
                );
                ts += FPP_B as u64;
            }

            assert_eq!(
                delivered_a,
                ROUNDS * FPP_B,
                "b_first={b_first} flow A frames"
            );
            assert_eq!(
                delivered_b,
                ROUNDS * FPP_B,
                "b_first={b_first} flow B frames"
            );
            assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
            assert_eq!(
                metrics.silence_packets.load(Ordering::Relaxed),
                initial_silence
            );

            adapter.remove(0);
            adapter.remove(1);
            adapter.poll();
            let mut returned = 0usize;
            while free_rx.try_recv().is_ok() {
                returned += 1;
            }
            assert_eq!(returned, POOL_BLOCKS);
        }
    }

    #[test]
    fn continuous_small_pool_prebuffer_above_max_fpp_respects_producer_budget() {
        // Even when prebuffer > max_fpp (e.g. n=48, prebuffer=48, pool=3 blocks=144 frames,
        // adapter depth=32, A/B FPP=32), min_start_frames must not exceed the real producer
        // pool budget (144 frames) and must start cleanly with 0 underflows.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 48;
        const PREBUFFER: usize = 48;
        const POOL_BLOCKS: usize = 3;
        const ADAPTER_DEPTH: usize = 32;
        const FPP: usize = 32;
        const PACKETS: usize = 60;

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        let (tx, rx) = sync_channel(ADAPTER_DEPTH);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter =
            Adapter::new(CHANNELS, ADAPTER_DEPTH, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_BLOCKS);

        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);
        let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

        let mut next_in = 0u64;
        for _ in 0..POOL_BLOCKS {
            publisher
                .publish(
                    next_in,
                    BLOCK_FRAMES,
                    false,
                    make_frame_indexed_block(next_in, BLOCK_FRAMES, CHANNELS, &free_tx),
                )
                .unwrap();
            next_in += BLOCK_FRAMES as u64;
        }

        let mut delivered_a = 0usize;
        let mut delivered_b = 0usize;
        let mut ts = FPP as u64;
        for _ in 0..PACKETS {
            adapter
                .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            adapter.commit(1);

            if payload_a.iter().any(|&b| b != 0) {
                delivered_a += FPP;
            }
            if payload_b.iter().any(|&b| b != 0) {
                delivered_b += FPP;
            }
            assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);

            while let Ok(mut blk) = free_rx.try_recv() {
                let base = next_in;
                for f in 0..BLOCK_FRAMES {
                    let sample = ((((base as usize + f) % 1000) + 1) as f32) / 1024.0;
                    for c in 0..CHANNELS {
                        blk.data[f * CHANNELS + c] = sample;
                    }
                }
                publisher.publish(base, BLOCK_FRAMES, false, blk).unwrap();
                next_in += BLOCK_FRAMES as u64;
            }
            ts += FPP as u64;
        }

        assert_eq!(delivered_a, PACKETS * FPP);
        assert_eq!(delivered_b, PACKETS * FPP);
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            initial_silence
        );

        adapter.remove(0);
        adapter.remove(1);
        adapter.poll();
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_BLOCKS);
    }

    #[test]
    fn deferred_block_ahead_of_finish_preserves_fifo_order() {
        const CHANNELS: usize = 12;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 48;
        const FPP: usize = 48;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(4);

        let map_a: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_b: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_a = vec![0u8; FPP * 8 * 3];
        let mut payload_b = vec![0u8; FPP * 4 * 3];

        // Register A and B at ts=0 so both are next at ts=48.
        adapter
            .prepare(0, 0, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 0, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        adapter.commit(1);

        // Fill capacity=2 with two 48-frame blocks.
        publisher
            .publish(
                0,
                48,
                false,
                make_frame_indexed_block(0, 48, CHANNELS, &free_tx),
            )
            .unwrap();
        publisher
            .publish(
                48,
                48,
                false,
                make_frame_indexed_block(48, 48, CHANNELS, &free_tx),
            )
            .unwrap();

        // Commit A48: source is full and round 48 is active waiting for B48.
        adapter
            .prepare(0, 48, FPP, &map_a, 3, &mut payload_a)
            .unwrap();
        adapter.commit(0);
        assert!(adapter.source.is_full());

        // Enqueue a 3rd block (12-frame tail) followed by Finish.
        publisher
            .publish(
                96,
                12,
                true,
                make_frame_indexed_block(96, 12, CHANNELS, &free_tx),
            )
            .unwrap();
        publisher.tx.send(Message::Finish).unwrap();

        // B48 prepares: the 3rd block must be deferred and Finish must NOT overtake it.
        adapter
            .prepare(1, 48, FPP, &map_b, 3, &mut payload_b)
            .unwrap();
        assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
        assert!(
            !adapter.source.is_finished(),
            "Finish must not overtake a deferred data block"
        );

        // Commit B48: round completes, block 0 is reclaimed, deferred tail block is pushed, then Finish runs.
        adapter.commit(1);
        assert!(adapter.source.is_finished());
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);

        // Drain the remaining 48 + 12 frames across ts=96 and ts=144.
        for ts in [96u64, 144u64] {
            adapter
                .prepare(0, ts, FPP, &map_a, 3, &mut payload_a)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, ts, FPP, &map_b, 3, &mut payload_b)
                .unwrap();
            assert_flows_aligned(&payload_a, 8, &payload_b, 4, FPP);
            adapter.commit(1);
        }

        assert!(metrics.drained.load(Ordering::Acquire));
        assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, 3);
    }

    #[test]
    fn staggered_mixed_fpp_flows_under_full_queue_preserve_alignment_without_underflow() {
        // Staggered mixed-FPP regression: Flow 0 (8 ch, fpp=48) bootstraps to next_ts=1008 and
        // Flow 1 (4 ch, fpp=32) bootstraps to next_ts=1024. Under full-queue overflow pressure
        // (both 48-frame and 960-frame prebuffers), starting a new round at [1008, 1056) must
        // include Flow 1 in round_pending so eviction is deferred until Flow 1 commits.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const CAPACITY: usize = 2;
        const POOL_SIZE: usize = 8;
        const FPP_0: usize = 48;
        const FPP_1: usize = 32;

        let map_0: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_1: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));

        for &prebuffer in &[48usize, 960usize] {
            let (tx, rx) = sync_channel(8);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let mut adapter =
                Adapter::new(CHANNELS, CAPACITY, prebuffer, rx, metrics.clone()).unwrap();
            let (free_tx, free_rx) = sync_channel(POOL_SIZE);
            for i in 0..POOL_SIZE {
                free_tx
                    .send(make_frame_indexed_block(
                        (i * BLOCK_FRAMES) as u64,
                        BLOCK_FRAMES,
                        CHANNELS,
                        &free_tx,
                    ))
                    .unwrap();
            }

            let mut payload_0 = vec![0u8; FPP_0 * 8 * 3];
            let mut payload_1 = vec![0u8; FPP_1 * 4 * 3];

            // Bootstrap staggered flows before audio starts:
            // Flow 0 (fpp=48) at ts=960 -> next_ts=1008; Flow 1 (fpp=32) at ts=992 -> next_ts=1024.
            adapter
                .prepare(0, 960, FPP_0, &map_0, 3, &mut payload_0)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, 992, FPP_1, &map_1, 3, &mut payload_1)
                .unwrap();
            adapter.commit(1);
            let initial_silence = metrics.silence_packets.load(Ordering::Relaxed);

            // Fill Source to capacity=2 (960 frames, meeting both 48 and 960 prebuffers).
            let mut next_block_first = 0u64;
            for _ in 0..CAPACITY {
                publisher
                    .publish(
                        next_block_first,
                        BLOCK_FRAMES,
                        false,
                        free_rx.try_recv().unwrap(),
                    )
                    .unwrap();
                next_block_first += BLOCK_FRAMES as u64;
            }
            adapter.poll();
            assert!(adapter.source.is_full());

            // Round 1 (staggered): Flow 0 starts [1008, 1056), Flow 1 is staggered at 1024.
            adapter
                .prepare(0, 1008, FPP_0, &map_0, 3, &mut payload_0)
                .unwrap();
            assert!(
                payload_0.iter().any(|&b| b != 0),
                "prebuffer={prebuffer}: expected audio on Flow 0 at ts=1008"
            );

            // Enqueue an overflowing block before Flow 0 commits.
            publisher
                .publish(
                    next_block_first,
                    BLOCK_FRAMES,
                    false,
                    free_rx.try_recv().unwrap(),
                )
                .unwrap();
            next_block_first += BLOCK_FRAMES as u64;

            adapter.commit(0);
            assert_eq!(
                metrics.overflows.load(Ordering::Acquire),
                0,
                "prebuffer={prebuffer}: eviction must be deferred while staggered Flow 1 is pending"
            );

            // Flow 1 prepares at 1024..1056: must read aligned frames 16..48 of Flow 0's packet.
            payload_1.fill(0);
            adapter
                .prepare(1, 1024, FPP_1, &map_1, 3, &mut payload_1)
                .unwrap();
            assert!(
                payload_1.iter().any(|&b| b != 0),
                "prebuffer={prebuffer}: expected audio on Flow 1 at ts=1024"
            );
            assert_flows_aligned(&payload_0[16 * 8 * 3..], 8, &payload_1, 4, FPP_1);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);

            // Committing Flow 1 completes [1008, 1056) and flushes the deferred eviction cleanly.
            adapter.commit(1);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);
            assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
            assert_eq!(
                metrics.silence_packets.load(Ordering::Relaxed),
                initial_silence
            );

            // Round 2 (aligned start at 1056, then symmetric stagger: Flow 1 at 1088, Flow 0 at 1104).
            let mut payload_0_1056 = vec![0u8; FPP_0 * 8 * 3];
            let mut payload_1_1056 = vec![0u8; FPP_1 * 4 * 3];
            adapter
                .prepare(0, 1056, FPP_0, &map_0, 3, &mut payload_0_1056)
                .unwrap();
            adapter.commit(0);
            adapter
                .prepare(1, 1056, FPP_1, &map_1, 3, &mut payload_1_1056)
                .unwrap();
            assert_flows_aligned(&payload_0_1056, 8, &payload_1_1056, 4, FPP_1);
            adapter.commit(1);

            // Now Flow 0 has next_ts=1104 and Flow 1 has next_ts=1088.
            // Flow 1 starts [1088, 1120) which contains Flow 0's next_ts=1104.
            let mut payload_1_1088 = vec![0u8; FPP_1 * 4 * 3];
            let mut payload_0_1104 = vec![0u8; FPP_0 * 8 * 3];
            adapter
                .prepare(1, 1088, FPP_1, &map_1, 3, &mut payload_1_1088)
                .unwrap();
            assert_flows_aligned(&payload_0_1056[32 * 8 * 3..], 8, &payload_1_1088, 4, 16);

            // Enqueue another overflowing block while Flow 0 is staggered inside [1088, 1120).
            publisher
                .publish(
                    next_block_first,
                    BLOCK_FRAMES,
                    false,
                    free_rx.try_recv().unwrap(),
                )
                .unwrap();
            adapter.commit(1);
            assert_eq!(
                metrics.overflows.load(Ordering::Acquire),
                1,
                "prebuffer={prebuffer}: eviction must be deferred while staggered Flow 0 (1104) is pending"
            );

            // Flow 0 prepares 1104..1152: first 16 frames align with second half of Flow 1's 1088..1120.
            // Expanding round_high_ts to 1152 pulls Flow 1 (next_ts=1120) into the active round,
            // keeping eviction deferred until Flow 1 finishes 1120..1152.
            adapter
                .prepare(0, 1104, FPP_0, &map_0, 3, &mut payload_0_1104)
                .unwrap();
            assert_flows_aligned(&payload_0_1104, 8, &payload_1_1088[16 * 4 * 3..], 4, 16);
            adapter.commit(0);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);

            // Finish with Flow 1 (1120..1152) aligning with Flow 0's 1104..1152 tail; committing
            // completes the LCM boundary at 1152 and flushes the deferred eviction.
            let mut payload_1_1120 = vec![0u8; FPP_1 * 4 * 3];
            adapter
                .prepare(1, 1120, FPP_1, &map_1, 3, &mut payload_1_1120)
                .unwrap();
            assert_flows_aligned(&payload_0_1104[16 * 8 * 3..], 8, &payload_1_1120, 4, FPP_1);
            adapter.commit(1);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 2);

            assert_eq!(
                metrics.underflows.load(Ordering::Acquire),
                0,
                "prebuffer={prebuffer}: expected 0 underflows"
            );
            assert_eq!(
                metrics.silence_packets.load(Ordering::Relaxed),
                initial_silence,
                "prebuffer={prebuffer}: expected 0 silence dropouts"
            );
            assert_eq!(metrics.clock_jumps.load(Ordering::Acquire), 0);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            adapter.remove(0);
            adapter.remove(1);
            adapter.poll();
            let mut returned = 0usize;
            while free_rx.try_recv().is_ok() {
                returned += 1;
            }
            assert_eq!(returned, POOL_SIZE);
        }
    }

    #[test]
    fn stale_peer_below_round_start_stays_excluded_after_round_expiration() {
        // After expire_stale_round_for_prepare clears a stale round caused by a stalled peer
        // (next_ts < timestamp), starting a new round on the active flow must NOT re-include
        // the stale peer in round_pending or re-pin full-queue evictions.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 48;
        const POOL_SIZE: usize = 8;
        const FPP_0: usize = 48;
        const FPP_1: usize = 32;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(POOL_SIZE);
        for i in 0..POOL_SIZE {
            free_tx
                .send(make_frame_indexed_block(
                    (i * BLOCK_FRAMES) as u64,
                    BLOCK_FRAMES,
                    CHANNELS,
                    &free_tx,
                ))
                .unwrap();
        }

        let map_0: [Option<usize>; 8] = std::array::from_fn(Some);
        let map_1: [Option<usize>; 4] = std::array::from_fn(|i| Some(8 + i));
        let mut payload_0 = vec![0u8; FPP_0 * 8 * 3];
        let mut payload_1 = vec![0u8; FPP_1 * 4 * 3];

        // Register Flow 0 (next_ts=1008) and Flow 1 (next_ts=1024).
        adapter
            .prepare(0, 960, FPP_0, &map_0, 3, &mut payload_0)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 992, FPP_1, &map_1, 3, &mut payload_1)
            .unwrap();
        adapter.commit(1);

        // Fill Source to capacity=2.
        let mut next_block_first = 0u64;
        for _ in 0..CAPACITY {
            publisher
                .publish(
                    next_block_first,
                    BLOCK_FRAMES,
                    false,
                    free_rx.try_recv().unwrap(),
                )
                .unwrap();
            next_block_first += BLOCK_FRAMES as u64;
        }
        adapter.poll();

        // Flow 0 starts at 1008 (including staggered Flow 1 at 1024), then Flow 1 stalls.
        adapter
            .prepare(0, 1008, FPP_0, &map_0, 3, &mut payload_0)
            .unwrap();
        adapter.commit(0);
        assert!(adapter.is_round_active());

        // Queue an overflow while Flow 1 is stalled at next_ts=1024.
        publisher
            .publish(
                next_block_first,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        next_block_first += BLOCK_FRAMES as u64;

        // Advance Flow 0 until expire_stale_round_for_prepare releases the stale round (ts - 1024 > 256).
        let mut ts = 1056u64;
        while ts.saturating_sub(1024) <= MAX_CATCHUP_LAG_FRAMES {
            adapter
                .prepare(0, ts, FPP_0, &map_0, 3, &mut payload_0)
                .unwrap();
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            adapter.commit(0);
            ts += FPP_0 as u64;
        }

        // This prepare expires the stale round and triggers eviction 1; the new round starts at `ts`
        // where stale Flow 1 has next_ts=1024 < ts, so Flow 1 must stay excluded.
        adapter
            .prepare(0, ts, FPP_0, &map_0, 3, &mut payload_0)
            .unwrap();
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 1);
        assert_eq!(adapter.round_pending, 1u32 << 0);
        adapter.commit(0);
        assert!(!adapter.is_round_active());
        ts += FPP_0 as u64;

        // Subsequent overflow must evict immediately without being re-pinned by stale Flow 1.
        publisher
            .publish(
                next_block_first,
                BLOCK_FRAMES,
                false,
                free_rx.try_recv().unwrap(),
            )
            .unwrap();
        adapter
            .prepare(0, ts, FPP_0, &map_0, 3, &mut payload_0)
            .unwrap();
        assert_eq!(metrics.overflows.load(Ordering::Acquire), 2);
        assert_eq!(adapter.round_pending, 1u32 << 0);
        adapter.commit(0);
        assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

        adapter.remove(0);
        adapter.remove(1);
        adapter.poll();
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        assert_eq!(returned, POOL_SIZE);
    }

    #[test]
    fn joining_earlier_flow_expands_active_round_lower_bound_for_peers() {
        // When an active round has round_ts=1024 and a flow joins with an earlier timestamp=1008,
        // round_start becomes 1008 and any peer with next_ts in [1008, 1024) must be included in
        // round_pending.
        const CHANNELS: usize = 12;
        const BLOCK_FRAMES: usize = 480;
        const CAPACITY: usize = 2;
        const PREBUFFER: usize = 48;

        let (tx, rx) = sync_channel(8);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(4);

        let map_0: [Option<usize>; 4] = [Some(0), Some(1), Some(2), Some(3)];
        let map_1: [Option<usize>; 4] = [Some(4), Some(5), Some(6), Some(7)];
        let map_2: [Option<usize>; 4] = [Some(8), Some(9), Some(10), Some(11)];
        let mut payload_48 = vec![0u8; 48 * 4 * 3];
        let mut payload_32 = vec![0u8; 32 * 4 * 3];
        let mut payload_16 = vec![0u8; 16 * 4 * 3];

        // Register Flow 0 (next_ts=1008), Flow 1 (next_ts=1024), Flow 2 (next_ts=1016).
        adapter
            .prepare(0, 960, 48, &map_0, 3, &mut payload_48)
            .unwrap();
        adapter.commit(0);
        adapter
            .prepare(1, 992, 32, &map_1, 3, &mut payload_32)
            .unwrap();
        adapter.commit(1);
        adapter
            .prepare(2, 1000, 16, &map_2, 3, &mut payload_16)
            .unwrap();
        adapter.commit(2);

        publisher
            .publish(
                0,
                BLOCK_FRAMES,
                false,
                make_frame_indexed_block(0, BLOCK_FRAMES, CHANNELS, &free_tx),
            )
            .unwrap();
        adapter.poll();

        // Flow 0 anchors at 1008, then simulate Flow 1 starting an active round at 1024..1056
        // before Flow 0 joins with earlier timestamp 1008..1056.
        adapter.begin_or_join_round(1, 1024, 32);
        assert_eq!(adapter.round_ts, Some(1024));
        assert_eq!(adapter.round_high_ts, 1056);
        assert_eq!(adapter.round_pending, 1u32 << 1);

        // Flow 0 joins with earlier timestamp 1008..1056: round_start=1008 must pull in Flow 2 (1016).
        adapter.begin_or_join_round(0, 1008, 48);
        assert_eq!(adapter.round_ts, Some(1008));
        assert_eq!(adapter.round_high_ts, 1056);
        assert_eq!(
            adapter.round_pending,
            (1u32 << 0) | (1u32 << 1) | (1u32 << 2)
        );

        adapter.remove(0);
        adapter.remove(1);
        adapter.remove(2);
        adapter.poll();
        assert!(free_rx.try_recv().is_ok());
    }

    #[test]
    fn remove_last_flow_resets_asrc_state_and_restarts_48f_prebuffer_without_extra_silence() {
        const CHANNELS: usize = 2;
        const FPP: usize = 48;
        const PREBUFFER: usize = 48;
        const CAPACITY: usize = 16;

        let (tx, rx) = sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let publisher = Publisher {
            tx,
            metrics: metrics.clone(),
        };
        let mut adapter = Adapter::new(CHANNELS, CAPACITY, PREBUFFER, rx, metrics.clone()).unwrap();
        let (free_tx, free_rx) = sync_channel(32);
        let map = [Some(0), Some(1)];
        let mut payload = vec![0u8; FPP * CHANNELS * 3];

        // Start two flows and drive enough packets for PI controller to populate state,
        // then simulate clock drift that moves asrc_ratio away from 1.0.
        adapter.prepare(0, 0, FPP, &map, 3, &mut payload).unwrap();
        adapter.commit(0);
        adapter.prepare(1, 0, FPP, &map, 3, &mut payload).unwrap();
        adapter.commit(1);

        for i in 0..6u64 {
            publisher
                .publish(
                    i * FPP as u64,
                    FPP,
                    false,
                    make_frame_indexed_block(i * FPP as u64, FPP, CHANNELS, &free_tx),
                )
                .unwrap();
        }
        let mut ts = FPP as u64;
        for _ in 0..4 {
            adapter.prepare(0, ts, FPP, &map, 3, &mut payload).unwrap();
            adapter.commit(0);
            adapter.prepare(1, ts, FPP, &map, 3, &mut payload).unwrap();
            adapter.commit(1);
            ts += FPP as u64;
        }
        // Explicitly perturb ASRC/PI state as occurs under sustained clock skew.
        adapter.asrc_ratio = 1.0001;
        adapter.pi_error_lpf = 12.5;
        adapter.pi_integral = 4.25;
        adapter.pi_packets = 100;
        adapter.pi_integrated_frames = 4800;

        // Removing one flow while another remains active must preserve anchor and ASRC state.
        adapter.remove(1);
        assert!(adapter.anchor.is_some());
        assert_eq!(adapter.asrc_ratio, 1.0001);
        assert_eq!(adapter.pi_packets, 100);

        // Removing the last active flow must clear anchor and reset all ASRC/PI/timeline state.
        adapter.remove(0);
        assert!(adapter.anchor.is_none());
        assert_eq!(adapter.asrc_ratio, 1.0);
        assert_eq!(adapter.pi_error_lpf, 0.0);
        assert_eq!(adapter.pi_integral, 0.0);
        assert_eq!(adapter.pi_packets, 0);
        assert_eq!(adapter.pi_integrated_frames, 0);
        assert!(adapter.timeline_next_net.is_none());
        assert_eq!(adapter.timeline_next_src, 0.0);
        assert!(adapter.timeline.iter().all(Option::is_none));

        // Drain recycled blocks from the first session.
        while free_rx.try_recv().is_ok() {}

        // Reconnect flow 0 on a 48-frame prebuffer:
        // Tick 1 registers flow 0 at next_frame() (emits 1 initial silence packet before data).
        let silence_before_reconnect = metrics.silence_packets.load(Ordering::Relaxed);
        adapter.prepare(0, ts, FPP, &map, 3, &mut payload).unwrap();
        adapter.commit(0);
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            silence_before_reconnect + 1
        );
        ts += FPP as u64;

        // Publish a single 48-frame block (matching prebuffer=48). With clean asrc_ratio==1.0,
        // the very next prepare() must emit audio immediately with 0 extra silence ticks
        // (stale asrc_ratio != 1.0 would have required >48 frames and emitted 2 extra silence ticks).
        let next_in = adapter.source.next_frame();
        publisher
            .publish(
                next_in,
                FPP,
                false,
                make_frame_indexed_block(next_in, FPP, CHANNELS, &free_tx),
            )
            .unwrap();
        adapter.prepare(0, ts, FPP, &map, 3, &mut payload).unwrap();
        adapter.commit(0);
        assert!(
            payload.iter().any(|&b| b != 0),
            "48-frame prebuffer reconnect must emit audio immediately with clean ASRC state"
        );
        assert_eq!(
            metrics.silence_packets.load(Ordering::Relaxed),
            silence_before_reconnect + 1,
            "reconnect must add 0 extra silence ticks after publishing 48 frames"
        );
    }
}
