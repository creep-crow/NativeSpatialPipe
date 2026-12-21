//! Native DSP-output blocks -> packet payload, without an ABI lease or PCM ring.
//! One owner serializes topology, publication, packet preparation and commit.
//! PTP scheduling / resampling belong above this source-frame layer.
use super::Block;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicU64, Ordering};
static NEXT_SOURCE: AtomicU64 = AtomicU64::new(1);

pub const MAX_FLOWS: usize = 32;
pub const MAX_CHANNELS_PER_FLOW: usize = 8;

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
    last_reclaimed_frame: Vec<f32>,
    last_reclaimed_index: Option<u64>,
}

impl Source {
    pub fn new(channels: usize, capacity: usize) -> Result<Self, Error> {
        if !(1..=16).contains(&channels) || !(1..=256).contains(&capacity) {
            return Err(Error::InvalidConfig);
        }
        let id = NEXT_SOURCE
            .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
            .map_err(|_| Error::InvalidConfig)?;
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
            last_reclaimed_frame: vec![0.0; channels],
            last_reclaimed_index: None,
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
        self.last_reclaimed_frame.fill(0.0);
        self.last_reclaimed_index = None;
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

    /// Retry-safe resampled S24 preparation using 4-point Catmull-Rom cubic
    /// interpolation anchored at `start_pos` with per-output-frame stride `step`.
    /// Delegates to `prepare` when `step == 1.0` and `start_pos` is integer-aligned.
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
        let flow = self
            .flows
            .get(index)
            .copied()
            .flatten()
            .ok_or(Error::InvalidFlow)?;
        if (step - 1.0).abs() == 0.0
            && start_pos >= 0.0
            && start_pos.fract() == 0.0
            && start_pos as u64 == flow.cursor
        {
            return self.prepare(index, frames, mapping, payload, pad_tail);
        }
        if self.closed {
            return Err(Error::Closed);
        }
        if !(2..=256).contains(&frames)
            || mapping.is_empty()
            || mapping.len() > MAX_CHANNELS_PER_FLOW
            || mapping.iter().flatten().any(|&c| c >= self.channels)
            || !start_pos.is_finite()
            || !step.is_finite()
            || start_pos < 0.0
            || step <= 0.0
        {
            return Err(Error::InvalidPacket);
        }
        let bytes = frames * mapping.len() * 3;
        if payload.len() < bytes {
            return Err(Error::InvalidPacket);
        }
        if self.next_frame == 0 {
            return Err(Error::SourceUnavailable);
        }
        let oldest = self.oldest_frame();
        let first_idx = start_pos.floor() as u64;
        if first_idx < oldest || first_idx >= self.next_frame {
            return Err(Error::SourceUnavailable);
        }
        let max_valid_frame = self.next_frame - 1;
        let mut valid_frames = 0usize;
        for k in 0..frames {
            let pos = start_pos + (k as f64) * step;
            let idx = pos.floor() as u64;
            if idx >= self.next_frame {
                break;
            }
            if !(pad_tail && self.finished) && pos.fract() > 0.0 && idx + 1 >= self.next_frame {
                return Err(Error::SourceUnavailable);
            }
            valid_frames += 1;
        }
        if valid_frames == 0 || (!(pad_tail && self.finished) && valid_frames < frames) {
            return Err(Error::SourceUnavailable);
        }
        // Validate the complete source range before touching the destination.
        let last_pos = start_pos + ((valid_frames - 1) as f64) * step;
        let last_idx = (last_pos.floor() as u64 + 2).min(max_valid_frame);
        let check_start = first_idx.saturating_sub(1).max(oldest);
        let mut hint = 0usize;
        for frame in check_start..=last_idx {
            let (b, offset) = self.find_hint(frame, &mut hint)?;
            for &channel in mapping.iter().flatten() {
                if !b.data[offset * self.channels + channel].is_finite() {
                    return Err(Error::NonFinite);
                }
            }
        }
        if let Some(prev_idx) = first_idx.checked_sub(1)
            && prev_idx < oldest
            && self.last_reclaimed_index == Some(prev_idx)
        {
            for &channel in mapping.iter().flatten() {
                if !self.last_reclaimed_frame[channel].is_finite() {
                    return Err(Error::NonFinite);
                }
            }
        }
        let mut output = 0;
        let mut hint = 0usize;
        for k in 0..valid_frames {
            let pos = start_pos + (k as f64) * step;
            let i = pos.floor() as u64;
            let t = pos - (i as f64);
            let (b1, o1) = self.find_hint(i, &mut hint)?;
            if t == 0.0 {
                for &channel in mapping {
                    let sample = channel.map_or(0.0, |c| b1.data[o1 * self.channels + c]);
                    let value = ((sample as f64).clamp(-1.0, 1.0) * 8_388_608.0)
                        .round()
                        .clamp(-8_388_608.0, 8_388_607.0) as i32;
                    payload[output..output + 3].copy_from_slice(&value.to_be_bytes()[1..]);
                    output += 3;
                }
            } else {
                let mut h2 = hint;
                let (b2, o2) = self.find_hint((i + 1).min(max_valid_frame), &mut h2)?;
                let mut h3 = h2;
                let (b3, o3) = self.find_hint((i + 2).min(max_valid_frame), &mut h3)?;
                let prev = i.checked_sub(1);
                let prev_block = prev.and_then(|p| {
                    let mut h0 = hint.saturating_sub(1);
                    self.find_hint(p, &mut h0).ok()
                });
                let use_reclaimed =
                    prev_block.is_none() && prev.is_some() && self.last_reclaimed_index == prev;
                for &channel in mapping {
                    let sample = match channel {
                        None => 0.0,
                        Some(c) => {
                            let y1 = b1.data[o1 * self.channels + c] as f64;
                            let y0 = if let Some((b0, o0)) = prev_block {
                                b0.data[o0 * self.channels + c] as f64
                            } else if use_reclaimed {
                                self.last_reclaimed_frame[c] as f64
                            } else {
                                y1
                            };
                            let y2 = b2.data[o2 * self.channels + c] as f64;
                            let y3 = b3.data[o3 * self.channels + c] as f64;
                            let c0 = y1;
                            let c1 = 0.5 * (y2 - y0);
                            let c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
                            let c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
                            ((c3 * t + c2) * t + c1) * t + c0
                        }
                    };
                    let value = (sample.clamp(-1.0, 1.0) * 8_388_608.0)
                        .round()
                        .clamp(-8_388_608.0, 8_388_607.0) as i32;
                    payload[output..output + 3].copy_from_slice(&value.to_be_bytes()[1..]);
                    output += 3;
                }
            }
        }
        payload[output..bytes].fill(0);
        let next_pos = start_pos + (frames as f64) * step;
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

    fn save_reclaimed_tail(&mut self, stored: &Stored) {
        if stored.end > stored.first {
            let last_offset = (stored.end - stored.first - 1) as usize;
            let start = last_offset * self.channels;
            let end = start + self.channels;
            if end <= stored.block.data.len() {
                self.last_reclaimed_frame
                    .copy_from_slice(&stored.block.data[start..end]);
                self.last_reclaimed_index = Some(stored.end - 1);
            }
        }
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
    #[test]
    fn resampled_prepare_interpolates_ramp_and_is_retry_safe() {
        let (tx, rx) = pool();
        let mut s = Source::new(1, 2).unwrap();
        let f = s.add_flow(0).unwrap();
        let ramp: Vec<f32> = (0..16).map(|i| (i as f32) / 32.0).collect();
        push(&mut s, 0, 16, block(1, ramp, &tx));
        let mut out1 = [0u8; 12];
        let mut out2 = [0u8; 12];
        let p1 = s
            .prepare_s24_resampled(f, 2.5, 1.0, 4, &[Some(0)], &mut out1, false)
            .unwrap();
        let p2 = s
            .prepare_s24_resampled(f, 2.5, 1.0, 4, &[Some(0)], &mut out2, false)
            .unwrap();
        assert_eq!(out1, out2);
        assert!(rx.try_recv().is_err());
        let decode = |b: &[u8]| -> f64 {
            let v = ((b[0] as i32) << 24 | (b[1] as i32) << 16 | (b[2] as i32) << 8) >> 8;
            (v as f64) / 8_388_608.0
        };
        assert!((decode(&out1[0..3]) - 2.5 / 32.0).abs() < 1e-5);
        assert!((decode(&out1[3..6]) - 3.5 / 32.0).abs() < 1e-5);
        s.commit(p1).unwrap();
        assert_eq!(s.commit(p2), Err(Error::StalePacket));
    }
}
