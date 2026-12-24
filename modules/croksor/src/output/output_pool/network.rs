//! Native DSP-output blocks -> packet payload, without an ABI lease or PCM ring.
//! One owner serializes topology, publication, packet preparation and commit.
//! PTP scheduling / resampling belong above this source-frame layer.
use super::Block;
use std::collections::VecDeque;
use std::sync::OnceLock;
use std::sync::atomic::{AtomicU64, Ordering};
static NEXT_SOURCE: AtomicU64 = AtomicU64::new(1);

pub const MAX_FLOWS: usize = 32;
pub const MAX_CHANNELS_PER_FLOW: usize = 8;
pub const SINC_HALF_WIDTH: usize = 48;

const SINC_TAPS: usize = SINC_HALF_WIDTH * 2;
const SINC_PHASES: usize = 512;
const SINC_CUTOFF: f64 = 0.458;
const SINC_KAISER_BETA: f64 = 11.5;

static SINC_TABLE: OnceLock<Box<[[f32; SINC_TAPS]]>> = OnceLock::new();

fn bessel_i0(x: f64) -> f64 {
    let half_x_sq = 0.25 * x * x;
    let mut sum = 1.0f64;
    let mut term = 1.0f64;
    let mut k = 1.0f64;
    loop {
        term *= half_x_sq / (k * k);
        sum += term;
        if term <= sum * 1e-16 {
            break;
        }
        k += 1.0;
    }
    sum
}

fn sinc_table() -> &'static [[f32; SINC_TAPS]] {
    SINC_TABLE.get_or_init(|| {
        let inv_i0_beta = 1.0 / bessel_i0(SINC_KAISER_BETA);
        let half_w = SINC_HALF_WIDTH as f64;
        let first_offset = -((SINC_HALF_WIDTH - 1) as isize);
        let mut table = vec![[0.0f32; SINC_TAPS]; SINC_PHASES + 1].into_boxed_slice();
        let mut raw = [0.0f64; SINC_TAPS];
        for (p, row) in table.iter_mut().enumerate() {
            let frac = (p as f64) / (SINC_PHASES as f64);
            let mut dc = 0.0f64;
            for (tap, raw_slot) in raw.iter_mut().enumerate() {
                let d = (first_offset + tap as isize) as f64 - frac;
                let ratio = d / half_w;
                let w = if ratio.abs() <= 1.0 {
                    let arg = (1.0 - ratio * ratio).max(0.0).sqrt();
                    let kaiser = bessel_i0(SINC_KAISER_BETA * arg) * inv_i0_beta;
                    let sinc = if d.abs() < 1e-12 {
                        2.0 * SINC_CUTOFF
                    } else {
                        (2.0 * std::f64::consts::PI * SINC_CUTOFF * d).sin()
                            / (std::f64::consts::PI * d)
                    };
                    sinc * kaiser
                } else {
                    0.0
                };
                *raw_slot = w;
                dc += w;
            }
            let inv_dc = if dc != 0.0 { 1.0 / dc } else { 1.0 };
            for (dst, &src) in row.iter_mut().zip(raw.iter()) {
                *dst = (src * inv_dc) as f32;
            }
        }
        table
    })
}

enum MappingPlan {
    Contiguous {
        base: usize,
        len: usize,
    },
    General {
        pairs: [(usize, usize); MAX_CHANNELS_PER_FLOW],
        count: usize,
    },
}

impl MappingPlan {
    fn new(mapping: &[Option<usize>]) -> Self {
        if let Some(Some(base)) = mapping.first() {
            let contiguous = mapping
                .iter()
                .enumerate()
                .all(|(i, &ch)| ch == Some(base + i));
            if contiguous {
                return Self::Contiguous {
                    base: *base,
                    len: mapping.len(),
                };
            }
        }
        let mut pairs = [(0usize, 0usize); MAX_CHANNELS_PER_FLOW];
        let mut count = 0usize;
        for (slot, &ch) in mapping.iter().enumerate() {
            if let Some(c) = ch {
                pairs[count] = (slot, c);
                count += 1;
            }
        }
        Self::General { pairs, count }
    }
}

#[allow(clippy::too_many_arguments)]
#[inline]
fn accumulate_span(
    data: &[f32],
    channels: usize,
    plan: &MappingPlan,
    row0: &[f32; SINC_TAPS],
    row1: Option<&[f32; SINC_TAPS]>,
    alpha: f32,
    tap_start: usize,
    frame_count: usize,
    acc: &mut [f32; MAX_CHANNELS_PER_FLOW],
) {
    let r0 = &row0[tap_start..tap_start + frame_count];
    match (plan, row1) {
        (MappingPlan::Contiguous { base, len }, Some(r1_full)) => {
            let r1 = &r1_full[tap_start..tap_start + frame_count];
            let base = *base;
            let len = *len;
            let acc_slice = &mut acc[..len];
            for (n, frame) in data.chunks_exact(channels).take(frame_count).enumerate() {
                let w0 = r0[n];
                let w = w0 + alpha * (r1[n] - w0);
                let src = &frame[base..base + len];
                for (dst, &s) in acc_slice.iter_mut().zip(src.iter()) {
                    *dst += w * s;
                }
            }
        }
        (MappingPlan::Contiguous { base, len }, None) => {
            let base = *base;
            let len = *len;
            let acc_slice = &mut acc[..len];
            for (n, frame) in data.chunks_exact(channels).take(frame_count).enumerate() {
                let w = r0[n];
                let src = &frame[base..base + len];
                for (dst, &s) in acc_slice.iter_mut().zip(src.iter()) {
                    *dst += w * s;
                }
            }
        }
        (MappingPlan::General { pairs, count }, Some(r1_full)) => {
            let r1 = &r1_full[tap_start..tap_start + frame_count];
            let active = &pairs[..*count];
            for (n, frame) in data.chunks_exact(channels).take(frame_count).enumerate() {
                let w0 = r0[n];
                let w = w0 + alpha * (r1[n] - w0);
                for &(slot, c) in active {
                    acc[slot] += w * frame[c];
                }
            }
        }
        (MappingPlan::General { pairs, count }, None) => {
            let active = &pairs[..*count];
            for (n, frame) in data.chunks_exact(channels).take(frame_count).enumerate() {
                let w = r0[n];
                for &(slot, c) in active {
                    acc[slot] += w * frame[c];
                }
            }
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    InvalidConfig,
    Closed,
    Discontinuity,
    QueueFull,
    InvalidBlock,
    InvalidFlow,
    TooManyFlows,
    SourceUnavailable,
    InvalidPacket,
    NonFinite,
    StalePacket,
}

/// Publication failure returns the exact block; the caller still owns it.
pub struct Rejected {
    pub error: Error,
    pub block: Box<Block>,
}
struct Stored {
    first: u64,
    end: u64,
    block: Box<Block>,
}
#[derive(Clone, Copy)]
struct Flow {
    cursor: u64,
    generation: u64,
}

/// Piecewise-linear resampling span within a packet.
/// For frame `k` in `0..frames`, the source position is evaluated as
/// `base_pos + ((base_offset + k) as f64) * step` so sub-spans sliced from a
/// shared timeline segment produce bit-identical `f64` positions across flows
/// with different packet sizes.
#[derive(Debug, Clone, Copy)]
pub struct ResampleSpan {
    pub base_pos: f64,
    pub base_offset: usize,
    pub step: f64,
    pub frames: usize,
}

#[inline]
fn is_unity_integer_span(span: ResampleSpan) -> bool {
    (span.step - 1.0).abs() == 0.0 && span.base_pos >= 0.0 && span.base_pos.fract() == 0.0
}

#[inline]
fn quantize_s24(sample: f32) -> [u8; 3] {
    let value = ((sample as f64).clamp(-1.0, 1.0) * 8_388_608.0)
        .round()
        .clamp(-8_388_608.0, 8_388_607.0) as i32;
    let be = value.to_be_bytes();
    [be[1], be[2], be[3]]
}

/// A prepared payload does not advance consumption. Commit only after a full
/// successful datagram send. Failed sends can retry while retaining the blocks.
#[derive(Debug, Clone, Copy)]
pub struct Prepared {
    source: u64,
    flow: usize,
    generation: u64,
    first: u64,
    end: u64,
    pub payload_bytes: usize,
}

pub struct Source {
    id: u64,
    channels: usize,
    capacity: usize,
    blocks: VecDeque<Stored>,
    flows: [Option<Flow>; MAX_FLOWS],
    next_frame: u64,
    generation: u64,
    tail: bool,
    finished: bool,
    closed: bool,
    accepted: u64,
    recycled: u64,
    reclaimed_history: Vec<f32>,
    reclaimed_end: u64,
    reclaimed_len: usize,
}

impl Source {
    pub fn new(channels: usize, capacity: usize) -> Result<Self, Error> {
        if !(1..=16).contains(&channels) || !(1..=256).contains(&capacity) {
            return Err(Error::InvalidConfig);
        }
        let id = NEXT_SOURCE
            .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
            .map_err(|_| Error::InvalidConfig)?;
        let _ = sinc_table();
        Ok(Self {
            id,
            channels,
            capacity,
            blocks: VecDeque::with_capacity(capacity),
            flows: [None; MAX_FLOWS],
            next_frame: 0,
            generation: 0,
            tail: false,
            finished: false,
            closed: false,
            accepted: 0,
            recycled: 0,
            reclaimed_history: vec![0.0; SINC_HALF_WIDTH * channels],
            reclaimed_end: 0,
            reclaimed_len: 0,
        })
    }

    /// Clears and recycles all queued blocks without allocating a new VecDeque.
    pub fn reset_in_place(&mut self) {
        while let Some(stored) = self.blocks.pop_front() {
            let recycle = stored.block.recycle.clone();
            let _ = recycle.try_send(stored.block);
        }
        self.id = NEXT_SOURCE.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
        self.flows.fill(None);
        self.next_frame = 0;
        self.generation = self.generation.wrapping_add(1);
        self.tail = false;
        self.finished = false;
        self.closed = false;
        self.accepted = 0;
        self.recycled = 0;
        self.reclaimed_history.fill(0.0);
        self.reclaimed_end = 0;
        self.reclaimed_len = 0;
    }

    /// Evicts and recycles the oldest queued block on queue saturation,
    /// advancing any lagging flow cursors to the new oldest available frame.
    pub fn evict_oldest(&mut self) -> Option<u64> {
        let stored = self.blocks.pop_front()?;
        self.save_reclaimed_tail(&stored);
        let recycle = stored.block.recycle.clone();
        let _ = recycle.try_send(stored.block);
        self.recycled += 1;
        let oldest = self.blocks.front().map_or(self.next_frame, |b| b.first);
        for flow in self.flows.iter_mut().flatten() {
            if flow.cursor < oldest {
                flow.cursor = oldest;
            }
        }
        Some(oldest)
    }

    pub fn oldest_frame(&self) -> u64 {
        self.blocks.front().map_or(self.next_frame, |b| b.first)
    }

    pub fn is_full(&self) -> bool {
        self.blocks.len() >= self.capacity
    }

    pub fn counts(&self) -> (u64, u64, usize) {
        (self.accepted, self.recycled, self.blocks.len())
    }

    pub fn next_frame(&self) -> u64 {
        self.next_frame
    }
    pub fn cursor(&self, index: usize) -> Result<u64, Error> {
        self.flows
            .get(index)
            .copied()
            .flatten()
            .map(|f| f.cursor)
            .ok_or(Error::InvalidFlow)
    }
    pub fn available(&self, index: usize) -> Result<u64, Error> {
        Ok(self.next_frame - self.cursor(index)?)
    }
    pub fn is_finished(&self) -> bool {
        self.finished
    }
    pub fn seek(&mut self, index: usize, first: u64) -> Result<(), Error> {
        let oldest = self.blocks.front().map_or(self.next_frame, |b| b.first);
        if first < oldest || first > self.next_frame {
            return Err(Error::SourceUnavailable);
        }
        self.flows
            .get_mut(index)
            .and_then(Option::as_mut)
            .ok_or(Error::InvalidFlow)?
            .cursor = first;
        self.reclaim();
        Ok(())
    }

    pub fn add_flow(&mut self, first: u64) -> Result<usize, Error> {
        if self.closed {
            return Err(Error::Closed);
        }
        let oldest = self.blocks.front().map_or(self.next_frame, |b| b.first);
        if first < oldest || first > self.next_frame {
            return Err(Error::SourceUnavailable);
        }
        let index = self
            .flows
            .iter()
            .position(Option::is_none)
            .ok_or(Error::TooManyFlows)?;
        self.generation = self.generation.checked_add(1).ok_or(Error::InvalidFlow)?;
        self.flows[index] = Some(Flow {
            cursor: first,
            generation: self.generation,
        });
        Ok(index)
    }

    pub fn remove_flow(&mut self, index: usize) -> Result<(), Error> {
        if self.flows.get_mut(index).and_then(Option::take).is_none() {
            return Err(Error::InvalidFlow);
        }
        self.reclaim();
        Ok(())
    }

    /// Called with the existing block after exclusive in-place DSP finishes.
    /// No allocation, sample conversion or pointer/token ABI crossing occurs.
    pub fn push(
        &mut self,
        first: u64,
        frames: usize,
        tail: bool,
        block: Box<Block>,
    ) -> Result<(), Rejected> {
        let end = first.checked_add(frames as u64);
        let error = if self.closed || self.finished {
            Some(Error::Closed)
        } else if frames == 0
            || block.channels != self.channels
            || frames
                .checked_mul(self.channels)
                .is_none_or(|n| n > block.data.len())
        {
            Some(Error::InvalidBlock)
        } else if first != self.next_frame || end.is_none() || (self.tail && !tail) {
            Some(Error::Discontinuity)
        } else if self.blocks.len() == self.capacity {
            Some(Error::QueueFull)
        } else {
            None
        };
        if let Some(error) = error {
            return Err(Rejected { error, block });
        }
        self.next_frame = end.unwrap();
        self.tail |= tail;
        self.accepted += 1;
        self.blocks.push_back(Stored {
            first,
            end: self.next_frame,
            block,
        });
        // No subscriber: discard that time interval and return storage now.
        self.reclaim();
        Ok(())
    }

    /// Encodes audio samples only; the caller writes the protocol timestamp/header
    /// into its own preallocated datagram. None denotes an intentionally silent slot.
    pub fn prepare_s24(
        &self,
        index: usize,
        frames: usize,
        mapping: &[Option<usize>],
        payload: &mut [u8],
    ) -> Result<Prepared, Error> {
        self.prepare(index, frames, mapping, payload, false)
    }

    /// At EOF only, pad the final datagram with silence, consuming valid frames only.
    pub fn prepare_s24_tail(
        &self,
        index: usize,
        frames: usize,
        mapping: &[Option<usize>],
        payload: &mut [u8],
    ) -> Result<Prepared, Error> {
        self.prepare(index, frames, mapping, payload, true)
    }

    /// Retry-safe resampled S24 preparation using a zero-phase 96-tap polyphase
    /// Kaiser-windowed sinc filter anchored at `start_pos` with per-output-frame
    /// stride `step`. Delegates to `prepare` when `step == 1.0` and `start_pos`
    /// is integer-aligned.
    pub fn prepare_s24_resampled(
        &self,
        index: usize,
        start_pos: f64,
        step: f64,
        frames: usize,
        mapping: &[Option<usize>],
        payload: &mut [u8],
        pad_tail: bool,
    ) -> Result<Prepared, Error> {
        self.prepare_s24_resampled_spans(
            index,
            &[ResampleSpan {
                base_pos: start_pos,
                base_offset: 0,
                step,
                frames,
            }],
            mapping,
            payload,
            pad_tail,
        )
    }

    /// Retry-safe piecewise-linear resampled S24 preparation across one or more
    /// contiguous `ResampleSpan`s. Delegates to `prepare` when every span is
    /// unity-rate integer-aligned starting at `flow.cursor`.
    pub fn prepare_s24_resampled_spans(
        &self,
        index: usize,
        spans: &[ResampleSpan],
        mapping: &[Option<usize>],
        payload: &mut [u8],
        pad_tail: bool,
    ) -> Result<Prepared, Error> {
        let flow = self
            .flows
            .get(index)
            .copied()
            .flatten()
            .ok_or(Error::InvalidFlow)?;
        if spans.is_empty() {
            return Err(Error::InvalidPacket);
        }
        let mut total_frames = 0usize;
        let mut all_unity_at_cursor = true;
        let mut expected_cursor = flow.cursor;
        for &span in spans {
            if span.frames == 0
                || !span.base_pos.is_finite()
                || !span.step.is_finite()
                || span.base_pos < 0.0
                || span.step <= 0.0
            {
                return Err(Error::InvalidPacket);
            }
            total_frames = total_frames
                .checked_add(span.frames)
                .ok_or(Error::InvalidPacket)?;
            if all_unity_at_cursor {
                if !is_unity_integer_span(span) {
                    all_unity_at_cursor = false;
                } else if let Some(start_frame) =
                    (span.base_pos as u64).checked_add(span.base_offset as u64)
                    && start_frame == expected_cursor
                {
                    expected_cursor = expected_cursor.saturating_add(span.frames as u64);
                } else {
                    all_unity_at_cursor = false;
                }
            }
        }
        if all_unity_at_cursor {
            return self.prepare(index, total_frames, mapping, payload, pad_tail);
        }
        if self.closed {
            return Err(Error::Closed);
        }
        if !(2..=256).contains(&total_frames)
            || mapping.is_empty()
            || mapping.len() > MAX_CHANNELS_PER_FLOW
            || mapping.iter().flatten().any(|&c| c >= self.channels)
        {
            return Err(Error::InvalidPacket);
        }
        let bytes = total_frames * mapping.len() * 3;
        if payload.len() < bytes {
            return Err(Error::InvalidPacket);
        }
        if self.next_frame == 0 {
            return Err(Error::SourceUnavailable);
        }
        let oldest = self.oldest_frame();
        let max_valid_frame = self.next_frame - 1;
        let mut valid_frames = 0usize;
        let mut min_tap = u64::MAX;
        let mut max_tap = 0u64;
        'bounds: for &span in spans {
            let unity = is_unity_integer_span(span);
            let base_frame = if unity { span.base_pos as u64 } else { 0 };
            for k in 0..span.frames {
                let idx = if unity {
                    base_frame
                        .checked_add((span.base_offset + k) as u64)
                        .ok_or(Error::InvalidPacket)?
                } else {
                    let pos = span.base_pos + ((span.base_offset + k) as f64) * span.step;
                    pos.floor() as u64
                };
                if idx < oldest {
                    return Err(Error::SourceUnavailable);
                }
                if idx >= self.next_frame {
                    break 'bounds;
                }
                if !unity
                    && !(pad_tail && self.finished)
                    && idx.saturating_add(SINC_HALF_WIDTH as u64) >= self.next_frame
                {
                    return Err(Error::SourceUnavailable);
                }
                if unity {
                    min_tap = min_tap.min(idx);
                    max_tap = max_tap.max(idx);
                } else {
                    min_tap = min_tap.min(idx.saturating_sub((SINC_HALF_WIDTH - 1) as u64));
                    max_tap = max_tap.max(
                        idx.saturating_add(SINC_HALF_WIDTH as u64)
                            .min(max_valid_frame),
                    );
                }
                valid_frames += 1;
            }
        }
        if valid_frames == 0 || (!(pad_tail && self.finished) && valid_frames < total_frames) {
            return Err(Error::SourceUnavailable);
        }
        // Validate every source and history tap before touching the destination.
        if min_tap < oldest {
            for frame in min_tap..oldest {
                if let Some(hist_frame) = self.history_frame(frame) {
                    for &channel in mapping.iter().flatten() {
                        if !hist_frame[channel].is_finite() {
                            return Err(Error::NonFinite);
                        }
                    }
                }
            }
        }
        let check_start = min_tap.max(oldest);
        let mut hint = 0usize;
        for frame in check_start..=max_tap {
            let (b, offset) = self.find_hint(frame, &mut hint)?;
            for &channel in mapping.iter().flatten() {
                if !b.data[offset * self.channels + channel].is_finite() {
                    return Err(Error::NonFinite);
                }
            }
        }

        let table = sinc_table();
        let plan = MappingPlan::new(mapping);
        let mut output = 0;
        let mut block_hint = 0usize;
        let history_start = self.reclaimed_end.saturating_sub(self.reclaimed_len as u64);
        let mut remaining_valid = valid_frames;
        for &span in spans {
            if remaining_valid == 0 {
                break;
            }
            let span_valid = span.frames.min(remaining_valid);
            remaining_valid -= span_valid;
            if is_unity_integer_span(span) {
                let base_frame = span.base_pos as u64;
                for k in 0..span_valid {
                    let frame = base_frame + ((span.base_offset + k) as u64);
                    if block_hint >= self.blocks.len() || self.blocks[block_hint].first > frame {
                        block_hint = 0;
                    }
                    let (block, offset) = self.find_hint(frame, &mut block_hint)?;
                    for &channel in mapping {
                        let sample =
                            channel.map_or(0.0, |c| block.data[offset * self.channels + c]);
                        payload[output..output + 3].copy_from_slice(&quantize_s24(sample));
                        output += 3;
                    }
                }
                continue;
            }
            for k in 0..span_valid {
                let pos = span.base_pos + ((span.base_offset + k) as f64) * span.step;
                let i = pos.floor() as u64;
                let t = pos - (i as f64);

                let phase_pos = t * (SINC_PHASES as f64);
                let p_idx = phase_pos as usize;
                let (row0, row1, alpha) = if p_idx >= SINC_PHASES {
                    (&table[SINC_PHASES], None, 0.0f32)
                } else {
                    let a = phase_pos - (p_idx as f64);
                    if a <= 1e-7 {
                        (&table[p_idx], None, 0.0f32)
                    } else if a >= 1.0 - 1e-7 {
                        (&table[p_idx + 1], None, 0.0f32)
                    } else {
                        (&table[p_idx], Some(&table[p_idx + 1]), a as f32)
                    }
                };

                let mut acc = [0.0f32; MAX_CHANNELS_PER_FLOW];
                let first_frame = i.saturating_sub((SINC_HALF_WIDTH - 1) as u64);
                let mut tap = if i < (SINC_HALF_WIDTH - 1) as u64 {
                    ((SINC_HALF_WIDTH - 1) as u64 - i) as usize
                } else {
                    0
                };
                let end_frame = i
                    .saturating_add(SINC_HALF_WIDTH as u64 + 1)
                    .min(self.next_frame);
                let mut frame = first_frame;

                if frame < oldest {
                    let hist_limit = end_frame.min(oldest);
                    if frame < history_start {
                        let skip = (hist_limit.min(history_start) - frame) as usize;
                        frame += skip as u64;
                        tap += skip;
                    }
                    let avail_end = hist_limit.min(self.reclaimed_end);
                    while frame < avail_end {
                        let slot = (frame as usize) % SINC_HALF_WIDTH;
                        let contiguous = ((avail_end - frame) as usize).min(SINC_HALF_WIDTH - slot);
                        let data_start = slot * self.channels;
                        let data_end = (slot + contiguous) * self.channels;
                        accumulate_span(
                            &self.reclaimed_history[data_start..data_end],
                            self.channels,
                            &plan,
                            row0,
                            row1,
                            alpha,
                            tap,
                            contiguous,
                            &mut acc,
                        );
                        frame += contiguous as u64;
                        tap += contiguous;
                    }
                    if frame < hist_limit {
                        let skip = (hist_limit - frame) as usize;
                        frame += skip as u64;
                        tap += skip;
                    }
                }

                if block_hint >= self.blocks.len() || self.blocks[block_hint].first > frame {
                    block_hint = 0;
                }
                while block_hint < self.blocks.len() && self.blocks[block_hint].end <= frame {
                    block_hint += 1;
                }
                let mut b_idx = block_hint;
                while frame < end_frame {
                    let stored = self.blocks.get(b_idx).ok_or(Error::SourceUnavailable)?;
                    let offset = (frame - stored.first) as usize;
                    let contiguous = (end_frame.min(stored.end) - frame) as usize;
                    let data_start = offset * self.channels;
                    let data_end = (offset + contiguous) * self.channels;
                    accumulate_span(
                        &stored.block.data[data_start..data_end],
                        self.channels,
                        &plan,
                        row0,
                        row1,
                        alpha,
                        tap,
                        contiguous,
                        &mut acc,
                    );
                    frame += contiguous as u64;
                    tap += contiguous;
                    b_idx += 1;
                }

                for &sample in acc.iter().take(mapping.len()) {
                    payload[output..output + 3].copy_from_slice(&quantize_s24(sample));
                    output += 3;
                }
            }
        }
        payload[output..bytes].fill(0);
        let last_span = spans[spans.len() - 1];
        let next_pos = last_span.base_pos
            + ((last_span.base_offset + last_span.frames) as f64) * last_span.step;
        let end = if pad_tail && self.finished && next_pos >= self.next_frame as f64 {
            self.next_frame
        } else {
            (next_pos.floor() as u64)
                .min(self.next_frame)
                .max(flow.cursor)
        };
        Ok(Prepared {
            source: self.id,
            flow: index,
            generation: flow.generation,
            first: flow.cursor,
            end,
            payload_bytes: bytes,
        })
    }

    fn prepare(
        &self,
        index: usize,
        frames: usize,
        mapping: &[Option<usize>],
        payload: &mut [u8],
        pad_tail: bool,
    ) -> Result<Prepared, Error> {
        let flow = self
            .flows
            .get(index)
            .copied()
            .flatten()
            .ok_or(Error::InvalidFlow)?;
        if self.closed {
            return Err(Error::Closed);
        }
        if !(2..=256).contains(&frames)
            || mapping.is_empty()
            || mapping.len() > MAX_CHANNELS_PER_FLOW
            || mapping.iter().flatten().any(|&c| c >= self.channels)
        {
            return Err(Error::InvalidPacket);
        }
        let bytes = frames * mapping.len() * 3;
        if payload.len() < bytes {
            return Err(Error::InvalidPacket);
        }
        let requested_end = flow
            .cursor
            .checked_add(frames as u64)
            .ok_or(Error::InvalidPacket)?;
        let end = if pad_tail && self.finished {
            requested_end.min(self.next_frame)
        } else {
            requested_end
        };
        if end > self.next_frame || end == flow.cursor {
            return Err(Error::SourceUnavailable);
        }
        // Validate the complete source range before touching the destination.
        for frame in flow.cursor..end {
            let (b, offset) = self.find(frame)?;
            for &channel in mapping.iter().flatten() {
                if !b.data[offset * self.channels + channel].is_finite() {
                    return Err(Error::NonFinite);
                }
            }
        }
        let mut output = 0;
        for frame in flow.cursor..end {
            let (block, offset) = self.find(frame)?;
            for &channel in mapping {
                let sample = channel.map_or(0.0, |c| block.data[offset * self.channels + c]);
                let value = ((sample as f64).clamp(-1.0, 1.0) * 8_388_608.0)
                    .round()
                    .clamp(-8_388_608.0, 8_388_607.0) as i32;
                payload[output..output + 3].copy_from_slice(&value.to_be_bytes()[1..]);
                output += 3;
            }
        }
        payload[output..bytes].fill(0);
        Ok(Prepared {
            source: self.id,
            flow: index,
            generation: flow.generation,
            first: flow.cursor,
            end,
            payload_bytes: bytes,
        })
    }

    pub fn commit(&mut self, packet: Prepared) -> Result<(), Error> {
        if packet.source != self.id {
            return Err(Error::StalePacket);
        }
        let flow = self
            .flows
            .get_mut(packet.flow)
            .and_then(Option::as_mut)
            .ok_or(Error::StalePacket)?;
        if flow.generation != packet.generation || flow.cursor != packet.first {
            return Err(Error::StalePacket);
        }
        flow.cursor = packet.end;
        self.reclaim();
        Ok(())
    }

    /// End of publication; queued audio remains readable until flows drain.
    pub fn finish(&mut self) {
        self.finished = true;
    }
    pub fn drained(&self) -> bool {
        self.finished && self.blocks.is_empty()
    }

    pub fn abort(&mut self) {
        self.closed = true;
        self.flows.fill(None);
        self.reclaim();
    }

    fn find(&self, frame: u64) -> Result<(&Block, usize), Error> {
        self.blocks
            .iter()
            .find(|b| b.first <= frame && frame < b.end)
            .map(|b| (&*b.block, (frame - b.first) as usize))
            .ok_or(Error::SourceUnavailable)
    }

    #[inline]
    fn find_hint(&self, frame: u64, hint: &mut usize) -> Result<(&Block, usize), Error> {
        while let Some(b) = self.blocks.get(*hint) {
            if frame < b.first {
                break;
            }
            if frame < b.end {
                return Ok((&*b.block, (frame - b.first) as usize));
            }
            *hint += 1;
        }
        self.find(frame)
    }

    #[inline]
    fn history_frame(&self, frame: u64) -> Option<&[f32]> {
        let start = self.reclaimed_end.saturating_sub(self.reclaimed_len as u64);
        if frame >= start && frame < self.reclaimed_end {
            let slot = (frame as usize) % SINC_HALF_WIDTH;
            let offset = slot * self.channels;
            Some(&self.reclaimed_history[offset..offset + self.channels])
        } else {
            None
        }
    }

    fn save_reclaimed_tail(&mut self, stored: &Stored) {
        if stored.end <= stored.first {
            return;
        }
        let block_frames = (stored.end - stored.first) as usize;
        let needed_samples = block_frames.saturating_mul(self.channels);
        if needed_samples > stored.block.data.len() {
            return;
        }
        if stored.first != self.reclaimed_end {
            self.reclaimed_len = 0;
        }
        let to_copy = block_frames.min(SINC_HALF_WIDTH);
        let mut frame = stored.end - (to_copy as u64);
        let mut remaining = to_copy;
        while remaining > 0 {
            let slot = (frame as usize) % SINC_HALF_WIDTH;
            let chunk = remaining.min(SINC_HALF_WIDTH - slot);
            let src_frame = (frame - stored.first) as usize;
            let src_start = src_frame * self.channels;
            let src_end = (src_frame + chunk) * self.channels;
            let dst_start = slot * self.channels;
            let dst_end = (slot + chunk) * self.channels;
            self.reclaimed_history[dst_start..dst_end]
                .copy_from_slice(&stored.block.data[src_start..src_end]);
            frame += chunk as u64;
            remaining -= chunk;
        }
        self.reclaimed_end = stored.end;
        self.reclaimed_len = self
            .reclaimed_len
            .saturating_add(block_frames)
            .min(SINC_HALF_WIDTH);
    }

    fn reclaim(&mut self) {
        let until = self
            .flows
            .iter()
            .flatten()
            .map(|f| f.cursor)
            .min()
            .unwrap_or(self.next_frame);
        while self.blocks.front().is_some_and(|b| b.end <= until) {
            let stored = self.blocks.pop_front().unwrap();
            self.save_reclaimed_tail(&stored);
            let block = stored.block;
            let recycle = block.recycle.clone();
            // A stopped pipeline has no free-pool receiver; dropping is correct.
            let _ = recycle.try_send(block);
            self.recycled += 1;
        }
    }
}

impl Drop for Source {
    fn drop(&mut self) {
        self.abort();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{Receiver, SyncSender, sync_channel};
    fn block(channels: usize, data: Vec<f32>, tx: &SyncSender<Box<Block>>) -> Box<Block> {
        Box::new(Block {
            channels,
            data,
            recycle: tx.clone(),
        })
    }
    fn pool() -> (SyncSender<Box<Block>>, Receiver<Box<Block>>) {
        sync_channel(16)
    }
    fn push(s: &mut Source, first: u64, frames: usize, b: Box<Block>) {
        assert!(s.push(first, frames, false, b).is_ok());
    }

    #[test]
    fn cross_block_quantization_and_success_only_recycle() {
        let (tx, rx) = pool();
        let mut s = Source::new(2, 4).unwrap();
        let f = s.add_flow(0).unwrap();
        push(&mut s, 0, 1, block(2, vec![-1., 0.5], &tx));
        push(&mut s, 1, 1, block(2, vec![1., -0.5], &tx));
        let mut out = [0; 18];
        let p = s
            .prepare_s24(f, 2, &[Some(1), None, Some(0)], &mut out)
            .unwrap();
        assert_eq!(
            out,
            [
                0x40, 0, 0, 0, 0, 0, 0x80, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0x7f, 0xff, 0xff
            ]
        );
        assert_eq!(p.payload_bytes, 18);
        assert!(rx.try_recv().is_err());
        let mut retry = [0; 18];
        s.prepare_s24(f, 2, &[Some(1), None, Some(0)], &mut retry)
            .unwrap();
        assert_eq!(retry, out);
        s.commit(p).unwrap();
        assert_eq!(s.counts(), (2, 2, 0));
        assert!(rx.try_recv().is_ok());
        assert!(rx.try_recv().is_ok());
        assert_eq!(s.commit(p), Err(Error::StalePacket));
    }
    #[test]
    fn slow_flow_retains_block_until_removed() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let fast = s.add_flow(0).unwrap();
        let slow = s.add_flow(0).unwrap();
        push(&mut s, 0, 4, block(1, vec![0.; 4], &tx));
        let p = s.prepare_s24(fast, 4, &[Some(0)], &mut [0; 12]).unwrap();
        s.commit(p).unwrap();
        assert!(rx.try_recv().is_err());
        s.remove_flow(slow).unwrap();
        assert!(rx.try_recv().is_ok());
        assert_eq!(s.counts(), (1, 1, 0));
    }
    #[test]
    fn rejected_publication_keeps_exact_block_and_cursor() {
        let (tx, _) = pool();
        let mut s = Source::new(1, 1).unwrap();
        s.add_flow(0).unwrap();
        push(&mut s, 0, 2, block(1, vec![0.; 2], &tx));
        let b = block(1, vec![1.; 2], &tx);
        let ptr = b.data.as_ptr();
        let rejected = s.push(2, 2, false, b).err().unwrap();
        assert_eq!(rejected.error, Error::QueueFull);
        assert_eq!(rejected.block.data.as_ptr(), ptr);
        assert_eq!(s.next_frame, 2);
        assert_eq!(s.counts(), (1, 0, 1));
    }
    #[test]
    fn unsubscribed_blocks_recycle_without_audio_copy() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 1).unwrap();
        let b = block(1, vec![0.; 4], &tx);
        let ptr = b.data.as_ptr();
        push(&mut s, 0, 4, b);
        assert_eq!(rx.try_recv().unwrap().data.as_ptr(), ptr);
        assert_eq!(s.add_flow(0), Err(Error::SourceUnavailable));
        assert!(s.add_flow(4).is_ok());
    }
    #[test]
    fn invalid_samples_and_missing_frames_do_not_touch_payload() {
        let (tx, _) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        push(&mut s, 0, 2, block(1, vec![0., f32::NAN], &tx));
        let mut out = [0xab; 12];
        assert!(matches!(
            s.prepare_s24(f, 2, &[Some(0)], &mut out),
            Err(Error::NonFinite)
        ));
        assert!(matches!(
            s.prepare_s24(f, 4, &[Some(0)], &mut out),
            Err(Error::SourceUnavailable)
        ));
        assert_eq!(out, [0xab; 12]);
        assert_eq!(s.flows[f].unwrap().cursor, 0);
    }
    #[test]
    fn replacement_flow_rejects_old_packet_and_abort_recycles() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let a = s.add_flow(0).unwrap();
        let b = s.add_flow(0).unwrap();
        push(&mut s, 0, 4, block(1, vec![0.; 4], &tx));
        let p = s.prepare_s24(a, 2, &[Some(0)], &mut [0; 6]).unwrap();
        s.remove_flow(a).unwrap();
        assert_eq!(s.add_flow(0).unwrap(), a);
        assert_eq!(s.commit(p), Err(Error::StalePacket));
        s.abort();
        assert!(rx.try_recv().is_ok());
        assert_eq!(s.remove_flow(b), Err(Error::InvalidFlow));
        assert_eq!(s.counts(), (1, 1, 0));
    }
    #[test]
    fn short_tail_stays_ordered_and_is_returned_on_drop() {
        let (tx, rx) = pool();
        {
            let mut s = Source::new(1, 3).unwrap();
            s.add_flow(0).unwrap();
            push(&mut s, 0, 2, block(1, vec![0.; 2], &tx));
            assert!(s.push(2, 1, true, block(1, vec![0.; 4], &tx)).is_ok());
            assert_eq!(
                s.push(3, 1, false, block(1, vec![0.; 1], &tx))
                    .err()
                    .unwrap()
                    .error,
                Error::Discontinuity
            );
        }
        assert!(rx.try_recv().is_ok());
        assert!(rx.try_recv().is_ok());
        assert!(rx.try_recv().is_err());
    }
    #[test]
    fn twelve_channels_two_flows_split_one_480_frame_pool_block() {
        let (tx, rx) = pool();
        let mut s = Source::new(12, 2).unwrap();
        let a = s.add_flow(0).unwrap();
        let b = s.add_flow(0).unwrap();
        let data: Vec<f32> = (0..480)
            .flat_map(|_| (0..12).map(|c| c as f32 / 16.))
            .collect();
        let original = data.as_ptr();
        push(&mut s, 0, 480, block(12, data, &tx));
        s.finish();
        assert!(!s.drained());
        let map_a: Vec<_> = (0..8).map(Some).collect();
        let map_b: Vec<_> = (8..12).map(Some).collect();
        for _ in 0..15 {
            let p = s.prepare_s24(a, 32, &map_a, &mut [0; 768]).unwrap();
            s.commit(p).unwrap();
        }
        assert!(rx.try_recv().is_err());
        for _ in 0..15 {
            let mut payload = [0; 384];
            let p = s.prepare_s24(b, 32, &map_b, &mut payload).unwrap();
            assert_eq!(&payload[..3], &[0x40, 0, 0]); // channel8 = 0.5
            s.commit(p).unwrap();
        }
        assert!(s.drained());
        assert_eq!(rx.try_recv().unwrap().data.as_ptr(), original);
        assert!(s.push(480, 2, true, block(12, vec![0.; 24], &tx)).is_err());
    }
    #[test]
    fn packet_cannot_be_committed_on_a_different_source() {
        let (tx, _) = pool();
        let mut a = Source::new(1, 2).unwrap();
        let mut b = Source::new(1, 2).unwrap();
        let fa = a.add_flow(0).unwrap();
        b.add_flow(0).unwrap();
        push(&mut a, 0, 2, block(1, vec![0.; 2], &tx));
        push(&mut b, 0, 2, block(1, vec![0.; 2], &tx));
        let p = a.prepare_s24(fa, 2, &[Some(0)], &mut [0; 6]).unwrap();
        assert_eq!(b.commit(p), Err(Error::StalePacket));
        a.commit(p).unwrap();
    }
    #[test]
    fn reset_in_place_recycles_blocks_and_invalidates_stale_packets() {
        let (tx, rx) = pool();
        let mut s = Source::new(2, 4).unwrap();
        let f = s.add_flow(0).unwrap();
        push(&mut s, 0, 4, block(2, vec![0.25; 8], &tx));
        let p = s
            .prepare_s24(f, 4, &[Some(0), Some(1)], &mut [0; 24])
            .unwrap();
        s.reset_in_place();
        assert!(rx.try_recv().is_ok());
        assert_eq!(s.counts(), (0, 0, 0));
        assert_eq!(s.next_frame(), 0);
        assert_eq!(s.commit(p), Err(Error::StalePacket));
        let f2 = s.add_flow(0).unwrap();
        push(&mut s, 0, 4, block(2, vec![0.5; 8], &tx));
        let mut out = [0u8; 24];
        let p2 = s.prepare_s24(f2, 4, &[Some(0), Some(1)], &mut out).unwrap();
        assert_eq!(&out[..3], &[0x40, 0, 0]);
        s.commit(p2).unwrap();
        assert!(rx.try_recv().is_ok());
    }
    #[test]
    fn evict_oldest_recycles_and_advances_lagging_flows() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        push(&mut s, 0, 4, block(1, vec![0.25; 4], &tx));
        push(&mut s, 4, 4, block(1, vec![0.5; 4], &tx));
        assert_eq!(s.evict_oldest(), Some(4));
        assert!(rx.try_recv().is_ok());
        assert_eq!(s.cursor(f).unwrap(), 4);
        push(&mut s, 8, 4, block(1, vec![0.75; 4], &tx));
        let mut out = [0u8; 12];
        let p = s.prepare_s24(f, 4, &[Some(0)], &mut out).unwrap();
        assert_eq!(&out[..3], &[0x40, 0, 0]);
        s.commit(p).unwrap();
        assert!(rx.try_recv().is_ok());
    }
    fn decode_s24(b: &[u8]) -> f64 {
        let v = ((b[0] as i32) << 24 | (b[1] as i32) << 16 | (b[2] as i32) << 8) >> 8;
        (v as f64) / 8_388_608.0
    }

    #[test]
    fn resampled_prepare_interpolates_ramp_and_is_retry_safe() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        let total = 128usize;
        let ramp: Vec<f32> = (0..total).map(|i| (i as f32) / (total as f32)).collect();
        push(&mut s, 0, total, block(1, ramp, &tx));
        let mut out1 = [0u8; 12];
        let mut out2 = [0u8; 12];
        let p1 = s
            .prepare_s24_resampled(f, 50.5, 1.0, 4, &[Some(0)], &mut out1, false)
            .unwrap();
        let p2 = s
            .prepare_s24_resampled(f, 50.5, 1.0, 4, &[Some(0)], &mut out2, false)
            .unwrap();
        assert_eq!(out1, out2);
        assert!(rx.try_recv().is_err());
        assert!((decode_s24(&out1[0..3]) - 50.5 / (total as f64)).abs() < 1e-5);
        assert!((decode_s24(&out1[3..6]) - 51.5 / (total as f64)).abs() < 1e-5);
        assert!((decode_s24(&out1[6..9]) - 52.5 / (total as f64)).abs() < 1e-5);
        assert!((decode_s24(&out1[9..12]) - 53.5 / (total as f64)).abs() < 1e-5);
        s.commit(p1).unwrap();
        assert_eq!(s.commit(p2), Err(Error::StalePacket));
    }

    #[test]
    fn resampled_prepare_rejects_insufficient_lookahead_without_touching_payload() {
        let (tx, _) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        // Need last idx (3) + SINC_HALF_WIDTH < next_frame, so 4 + SINC_HALF_WIDTH frames.
        // Push 1 frame short: 3 + SINC_HALF_WIDTH frames.
        let short_len = 3 + SINC_HALF_WIDTH;
        push(&mut s, 0, short_len, block(1, vec![0.25; short_len], &tx));
        let mut out = [0xab; 12];
        assert!(matches!(
            s.prepare_s24_resampled(f, 0.25, 1.0, 4, &[Some(0)], &mut out, false),
            Err(Error::SourceUnavailable)
        ));
        assert_eq!(out, [0xab; 12]);
        // Also reject when start_pos is integer-aligned but step != 1.0.
        assert!(matches!(
            s.prepare_s24_resampled(f, 0.0, 1.0 + 100e-6, 4, &[Some(0)], &mut out, false),
            Err(Error::SourceUnavailable)
        ));
        assert_eq!(out, [0xab; 12]);
        // Pushing 1 more frame satisfies full lookahead (idx=3, 3 + 48 = 51 < 52).
        push(&mut s, short_len as u64, 1, block(1, vec![0.25], &tx));
        assert!(
            s.prepare_s24_resampled(f, 0.25, 1.0, 4, &[Some(0)], &mut out, false)
                .is_ok()
        );
    }

    #[test]
    fn resampled_prepare_rejects_non_finite_in_history_and_lookahead() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 4).unwrap();
        let f = s.add_flow(0).unwrap();
        let mut blk0 = vec![0.1f32; 64];
        blk0[30] = f32::NAN; // Within H - 1 = 47 frames of frame 64.
        push(&mut s, 0, 64, block(1, blk0, &tx));
        push(&mut s, 64, 128, block(1, vec![0.1; 128], &tx));
        // Advance cursor to 64 via seek so blk0 is reclaimed into the H-frame history ring.
        s.seek(f, 64).unwrap();
        assert!(rx.try_recv().is_ok());
        let mut out = [0xcd; 12];
        assert!(matches!(
            s.prepare_s24_resampled(f, 64.25, 1.0, 4, &[Some(0)], &mut out, false),
            Err(Error::NonFinite)
        ));
        assert_eq!(out, [0xcd; 12]);

        // Also test NonFinite in the lookahead window of an active block.
        s.reset_in_place();
        let f2 = s.add_flow(0).unwrap();
        let mut blk = vec![0.1f32; 128];
        blk[3 + SINC_HALF_WIDTH] = f32::INFINITY;
        push(&mut s, 0, 128, block(1, blk, &tx));
        let mut out2 = [0xef; 12];
        assert!(matches!(
            s.prepare_s24_resampled(f2, 0.25, 1.0, 4, &[Some(0)], &mut out2, false),
            Err(Error::NonFinite)
        ));
        assert_eq!(out2, [0xef; 12]);
    }

    #[test]
    fn resampled_prepare_reclaimed_history_matches_contiguous_and_resets_cleanly() {
        let (tx, rx) = pool();
        let total = 256usize;
        let signal: Vec<f32> = (0..total)
            .map(|i| {
                (2.0 * std::f64::consts::PI * 3_000.0 * (i as f64) / 48_000.0).sin() as f32 * 0.5
            })
            .collect();

        // Reference: single contiguous block, no reclamation.
        let mut ref_src = Source::new(1, 4).unwrap();
        let ref_f = ref_src.add_flow(0).unwrap();
        push(&mut ref_src, 0, total, block(1, signal.clone(), &tx));
        let mut ref_out = [0u8; 32 * 3];
        ref_src
            .prepare_s24_resampled(
                ref_f,
                96.37,
                1.0 + 100e-6,
                32,
                &[Some(0)],
                &mut ref_out,
                false,
            )
            .unwrap();

        // Chunked source: 32-frame blocks, first 3 blocks (0..96) reclaimed into history.
        let mut s = Source::new(1, 16).unwrap();
        let f = s.add_flow(0).unwrap();
        for chunk_idx in 0..(total / 32) {
            let start = chunk_idx * 32;
            push(
                &mut s,
                start as u64,
                32,
                block(1, signal[start..start + 32].to_vec(), &tx),
            );
        }
        s.seek(f, 96).unwrap();
        for _ in 0..3 {
            assert!(rx.try_recv().is_ok());
        }
        let mut chunk_out = [0u8; 32 * 3];
        s.prepare_s24_resampled(
            f,
            96.37,
            1.0 + 100e-6,
            32,
            &[Some(0)],
            &mut chunk_out,
            false,
        )
        .unwrap();
        assert_eq!(chunk_out, ref_out);

        // Verify reset_in_place clears reclaimed history so stale samples never leak.
        s.reset_in_place();
        let f2 = s.add_flow(0).unwrap();
        push(&mut s, 0, 128, block(1, vec![0.0; 128], &tx));
        let mut zero_out = [0xff; 12];
        s.prepare_s24_resampled(f2, 0.5, 1.0, 4, &[Some(0)], &mut zero_out, false)
            .unwrap();
        assert_eq!(zero_out, [0u8; 12]);
    }

    #[test]
    fn resampled_prepare_zero_pads_startup_and_eof_tails() {
        let (tx, _) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        push(&mut s, 0, 128, block(1, vec![0.5; 128], &tx));
        let mut start_out = [0u8; 12];
        // At pos = 0.5, left taps before frame 0 are zero-padded rather than clamped.
        s.prepare_s24_resampled(f, 0.5, 1.0, 4, &[Some(0)], &mut start_out, false)
            .unwrap();
        let row_half = &sinc_table()[SINC_PHASES / 2];
        let expected_y0: f64 = row_half[(SINC_HALF_WIDTH - 1)..]
            .iter()
            .map(|&w| 0.5 * (w as f64))
            .sum();
        let y0 = decode_s24(&start_out[0..3]);
        assert!(
            (y0 - expected_y0).abs() < 1e-5 && (y0 - 0.5).abs() > 0.05,
            "startup tap should zero-pad (expected {expected_y0}, got {y0})"
        );

        // At EOF with pad_tail, right taps beyond next_frame are zero-padded.
        s.finish();
        let mut tail_out = [0u8; 12];
        s.prepare_s24_resampled(f, 126.5, 1.0, 4, &[Some(0)], &mut tail_out, true)
            .unwrap();
        let expected_y_tail: f64 = row_half[..SINC_HALF_WIDTH]
            .iter()
            .map(|&w| 0.5 * (w as f64))
            .sum();
        let y_tail = decode_s24(&tail_out[3..6]); // pos = 127.5
        assert!(
            (y_tail - expected_y_tail).abs() < 1e-5 && (y_tail - 0.5).abs() > 0.05,
            "EOF tap should zero-pad (expected {expected_y_tail}, got {y_tail})"
        );
        // Frames past next_frame (pos = 128.5, 129.5) are padded with silence.
        assert_eq!(&tail_out[6..12], &[0u8; 6]);
    }

    #[test]
    fn resampled_prepare_spectral_fidelity_under_100ppm_drift() {
        const FS: f64 = 48_000.0;
        const STEP: f64 = 1.0 + 100e-6;
        const BLOCK_FRAMES: usize = 480;
        const FPP: usize = 32;
        const SETTLE: usize = 128;
        const MEASURE_FRAMES: usize = 4096;
        const TOTAL_OUT: usize = SETTLE + MEASURE_FRAMES;
        const TOTAL_IN: usize =
            ((TOTAL_OUT as f64) * STEP) as usize + SINC_HALF_WIDTH + BLOCK_FRAMES * 2;

        let run_stream = |gen_sample: &dyn Fn(f64) -> f64| -> Vec<(f64, f64)> {
            let (tx, rx) = sync_channel(64);
            let mut s = Source::new(1, 32).unwrap();
            let f = s.add_flow(0).unwrap();
            let mut pushed = 0usize;
            let push_next = |s: &mut Source, pushed: &mut usize| {
                while rx.try_recv().is_ok() {}
                let data: Vec<f32> = (0..BLOCK_FRAMES)
                    .map(|k| gen_sample((*pushed + k) as f64) as f32)
                    .collect();
                push(s, *pushed as u64, BLOCK_FRAMES, block(1, data, &tx));
                *pushed += BLOCK_FRAMES;
            };
            // Pre-fill 2 blocks so lookahead is always available.
            push_next(&mut s, &mut pushed);
            push_next(&mut s, &mut pushed);

            let mut results = Vec::with_capacity(MEASURE_FRAMES);
            let mut pos = 0.0f64;
            let mut payload = [0u8; FPP * 3];
            let mut out_idx = 0usize;
            while out_idx < TOTAL_OUT {
                while (pushed as f64) < pos + (FPP as f64) * STEP + (SINC_HALF_WIDTH as f64) + 16.0
                    && pushed < TOTAL_IN
                {
                    push_next(&mut s, &mut pushed);
                }
                let p = s
                    .prepare_s24_resampled(f, pos, STEP, FPP, &[Some(0)], &mut payload, false)
                    .unwrap();
                for k in 0..FPP {
                    if out_idx >= SETTLE && results.len() < MEASURE_FRAMES {
                        let sample_pos = pos + (k as f64) * STEP;
                        results.push((sample_pos, decode_s24(&payload[k * 3..k * 3 + 3])));
                    }
                    out_idx += 1;
                }
                s.commit(p).unwrap();
                pos += (FPP as f64) * STEP;
            }
            results
        };

        // 1. Single-tone tests at 1, 10, 18, and 20 kHz under +100 ppm drift.
        for &freq_hz in &[1_000.0, 10_000.0, 18_000.0, 20_000.0] {
            let amp = 0.5;
            let samples =
                run_stream(&|t| amp * (2.0 * std::f64::consts::PI * freq_hz * t / FS).sin());
            let mut sig_pow = 0.0f64;
            let mut err_pow = 0.0f64;
            let mut cos_sum = 0.0f64;
            let mut sin_sum = 0.0f64;
            for &(p, y) in &samples {
                let phase = 2.0 * std::f64::consts::PI * freq_hz * p / FS;
                let ideal = amp * phase.sin();
                sig_pow += ideal * ideal;
                let err = y - ideal;
                err_pow += err * err;
                sin_sum += y * phase.sin();
                cos_sum += y * phase.cos();
            }
            let n = samples.len() as f64;
            let measured_amp = 2.0 * (sin_sum * sin_sum + cos_sum * cos_sum).sqrt() / n;
            let gain_err_db = 20.0 * (measured_amp / amp).log10();
            let sinad_db = 10.0 * (sig_pow / err_pow.max(1e-30)).log10();

            // Check AM ripple across 16 consecutive 256-sample windows using exact 2x2
            // least-squares sinusoidal fit (immune to non-integer cycle leakage).
            let mut min_env_db = f64::INFINITY;
            let mut max_env_db = f64::NEG_INFINITY;
            for window_idx in 0..(samples.len() / 256) {
                let chunk = &samples[window_idx * 256..(window_idx + 1) * 256];
                let mut ss = 0.0f64;
                let mut cc = 0.0f64;
                let mut sc = 0.0f64;
                let mut ys = 0.0f64;
                let mut yc = 0.0f64;
                for &(p, y) in chunk {
                    let phase = 2.0 * std::f64::consts::PI * freq_hz * p / FS;
                    let s = phase.sin();
                    let c = phase.cos();
                    ss += s * s;
                    cc += c * c;
                    sc += s * c;
                    ys += y * s;
                    yc += y * c;
                }
                let det = ss * cc - sc * sc;
                let a = (cc * ys - sc * yc) / det;
                let b = (ss * yc - sc * ys) / det;
                let env = (a * a + b * b).sqrt();
                let env_db = 20.0 * (env / amp).log10();
                min_env_db = min_env_db.min(env_db);
                max_env_db = max_env_db.max(env_db);
            }
            let am_ripple_db = max_env_db - min_env_db;

            assert!(
                gain_err_db.abs() <= 0.10,
                "{freq_hz} Hz gain error {gain_err_db:.4} dB exceeded +/-0.10 dB"
            );
            assert!(
                sinad_db >= 100.0,
                "{freq_hz} Hz SINAD {sinad_db:.2} dB below 100 dB"
            );
            assert!(
                am_ripple_db <= 0.05,
                "{freq_hz} Hz AM ripple {am_ripple_db:.4} dB p-p exceeded 0.05 dB"
            );
        }

        // 2. Multitone (1, 10, 18, 20 kHz) under +100 ppm drift.
        let tones = [1_000.0, 10_000.0, 18_000.0, 20_000.0];
        let tone_amp = 0.2;
        let multi = run_stream(&|t| {
            tones
                .iter()
                .map(|&f| tone_amp * (2.0 * std::f64::consts::PI * f * t / FS).sin())
                .sum()
        });
        let mut sig_pow = 0.0f64;
        let mut err_pow = 0.0f64;
        for &(p, y) in &multi {
            let ideal: f64 = tones
                .iter()
                .map(|&f| tone_amp * (2.0 * std::f64::consts::PI * f * p / FS).sin())
                .sum();
            sig_pow += ideal * ideal;
            let err = y - ideal;
            err_pow += err * err;
        }
        let multi_sinad_db = 10.0 * (sig_pow / err_pow.max(1e-30)).log10();
        assert!(
            multi_sinad_db >= 100.0,
            "multitone SINAD {multi_sinad_db:.2} dB below 100 dB"
        );

        // 3. Verify stopband rejection >= 100 dB at Nyquist (0.50 * Fs) across phases.
        let table = sinc_table();
        for &p in &[0usize, 128, 256, 384, 512] {
            let row = &table[p];
            let mut re = 0.0f64;
            let mut im = 0.0f64;
            for (tap, &w) in row.iter().enumerate() {
                let angle = std::f64::consts::PI * (tap as f64); // f = 0.50 * Fs
                re += (w as f64) * angle.cos();
                im += (w as f64) * angle.sin();
            }
            let mag_db = 20.0 * (re * re + im * im).sqrt().max(1e-15).log10();
            assert!(
                mag_db <= -100.0,
                "phase {p} Nyquist stopband {mag_db:.2} dB did not meet <= -100 dB"
            );
        }
    }

    #[test]
    fn sinc_table_initialized_before_streaming() {
        let _src = Source::new(2, 8).unwrap();
        assert!(
            SINC_TABLE.get().is_some(),
            "polyphase sinc table must be initialized in Source::new before streaming"
        );
    }

    #[test]
    fn resampled_spans_match_per_span_calls_across_slope_and_unity_transitions() {
        let (tx, _rx) = sync_channel(8);
        let mut s = Source::new(2, 4).unwrap();
        let f_multi = s.add_flow(0).unwrap();
        let f_single = s.add_flow(0).unwrap();
        let mut data = vec![0.0f32; 256 * 2];
        for i in 0..256 {
            let v =
                (2.0 * std::f64::consts::PI * 1000.0 * (i as f64) / 48_000.0).sin() as f32 * 0.5;
            data[i * 2] = v;
            data[i * 2 + 1] = -v;
        }
        s.push(
            0,
            256,
            false,
            Box::new(Block {
                channels: 2,
                data,
                recycle: tx,
            }),
        )
        .ok()
        .unwrap();

        let step1 = 1.0 + 75e-6;
        let step2 = 1.0 - 50e-6;
        let pos2 = 16.0 + 16.0 * step1;
        let spans = [
            ResampleSpan {
                base_pos: 0.0,
                base_offset: 0,
                step: 1.0,
                frames: 16,
            },
            ResampleSpan {
                base_pos: 16.0,
                base_offset: 0,
                step: step1,
                frames: 16,
            },
            ResampleSpan {
                base_pos: pos2,
                base_offset: 0,
                step: step2,
                frames: 16,
            },
        ];

        // Multi-span call (retried twice before commit to verify retry safety).
        let mut multi_out_1 = [0u8; 48 * 2 * 3];
        let mut multi_out_2 = [0u8; 48 * 2 * 3];
        let _p_retry = s
            .prepare_s24_resampled_spans(
                f_multi,
                &spans,
                &[Some(0), Some(1)],
                &mut multi_out_1,
                false,
            )
            .unwrap();
        let p_multi = s
            .prepare_s24_resampled_spans(
                f_multi,
                &spans,
                &[Some(0), Some(1)],
                &mut multi_out_2,
                false,
            )
            .unwrap();
        assert_eq!(multi_out_1, multi_out_2);

        // Separate single-span calls on f_single must produce bit-identical bytes.
        let mut single_out = [0u8; 48 * 2 * 3];
        let p0 = s
            .prepare_s24_resampled(
                f_single,
                0.0,
                1.0,
                16,
                &[Some(0), Some(1)],
                &mut single_out[0..16 * 6],
                false,
            )
            .unwrap();
        s.commit(p0).unwrap();
        let p1 = s
            .prepare_s24_resampled(
                f_single,
                16.0,
                step1,
                16,
                &[Some(0), Some(1)],
                &mut single_out[16 * 6..32 * 6],
                false,
            )
            .unwrap();
        s.commit(p1).unwrap();
        let p2 = s
            .prepare_s24_resampled(
                f_single,
                pos2,
                step2,
                16,
                &[Some(0), Some(1)],
                &mut single_out[32 * 6..48 * 6],
                false,
            )
            .unwrap();
        s.commit(p2).unwrap();
        s.commit(p_multi).unwrap();

        assert_eq!(multi_out_2, single_out);
        assert_eq!(s.cursor(f_multi).unwrap(), s.cursor(f_single).unwrap());
    }
}
