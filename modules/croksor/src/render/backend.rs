use super::{Engine, Mapping, Packet, err, telemetry};

pub(super) enum RoarMode {
    Olr(Engine),
}
pub(super) enum Backend {
    Roar(RoarMode),
    Lira(crate::spatial_input::Spatial, Mapping),
    Lsac(Box<Backend>, nsp_lsac_adapter::Stage, Vec<f32>, Vec<f32>),
}
impl Backend {
    pub(super) fn layout(&self) -> OutputLayout {
        let preset = match self {
            Self::Roar(RoarMode::Olr(e)) => e.layout,
            Self::Lira(e, _) => crate::layouts::get(e.layout_code).unwrap(),
            Self::Lsac(..) => {
                return OutputLayout {
                    id: "2.0",
                    channels: 2,
                };
            }
        };
        OutputLayout {
            id: preset.id,
            channels: preset.labels.len(),
        }
    }
    pub(super) fn is_lira(&self) -> bool {
        match self {
            Self::Lira(_, _) => true,
            Self::Lsac(core, ..) => core.is_lira(),
            _ => false,
        }
    }
    pub(super) fn channels(&self) -> usize {
        self.layout().channels
    }
    pub(super) fn process_into<'a>(
        &'a mut self,
        seq: u64,
        count: usize,
        data: &[u8],
        object_tap: &mut telemetry::Producer,
        out: &mut [f32],
    ) -> Result<Option<&'a [f32]>, String> {
        let channels = self.channels();
        match self {
            Self::Roar(RoarMode::Olr(e)) => {
                let pcm = e.process_tapped(seq, count, data, Some(object_tap))?;
                for i in 0..out.len() / channels {
                    for c in 0..channels {
                        out[i * channels + c] = pcm[c * (out.len() / channels) + i];
                    }
                }
                Ok(Some(pcm))
            }
            Self::Lira(e, m) => {
                e.process_into(seq, count, data, out)?;
                m.packets += 1;
                m.frames += (out.len() / channels) as u64;
                Ok(None)
            }
            Self::Lsac(core, stage, interleaved, planar) => {
                let n = out.len() / 2;
                let pcm = if let Self::Roar(RoarMode::Olr(engine)) = core.as_mut() {
                    engine.process_sources(
                        seq,
                        &[(0, count, data, 0)],
                        Some(object_tap),
                        false,
                        None,
                    )?;
                    if engine.last_full_discontinuity {
                        stage.reset();
                    }
                    stage.process(&mut engine.output)
                } else {
                    let resync_before = if let Self::Lira(spatial, _) = core.as_ref() {
                        Some(spatial.resync_count())
                    } else {
                        None
                    };
                    core.process_into(seq, count, data, object_tap, interleaved)?;
                    let resynced = if let Self::Lira(spatial, _) = core.as_ref() {
                        resync_before.is_some_and(|before| spatial.resync_count() != before)
                    } else {
                        false
                    };
                    for (frame, row) in interleaved.chunks_exact(12).enumerate() {
                        for (channel, sample) in row.iter().enumerate() {
                            planar[channel * n + frame] = *sample;
                        }
                    }
                    if resynced {
                        stage.reset();
                    }
                    stage.process(planar)
                };
                for (frame, dst) in out.chunks_exact_mut(2).enumerate() {
                    dst.copy_from_slice(&[pcm[frame], pcm[n + frame]]);
                }
                Ok(Some(pcm))
            }
        }
    }
    pub(super) fn object_tap_truncation(&self) -> (u64, u64) {
        match self {
            Self::Roar(RoarMode::Olr(engine)) => (
                engine.object_tap_truncated_records,
                engine.object_tap_truncated_blocks,
            ),
            Self::Lsac(core, ..) => core.object_tap_truncation(),
            _ => (0, 0),
        }
    }
    pub(super) fn timing(&self) -> (u64, u64, u64) {
        match self {
            Self::Roar(RoarMode::Olr(e)) => (e.decode_ns, e.metadata_ns, e.dsp_ns),
            Self::Lsac(core, ..) => core.timing(),
            _ => (0, 0, 0),
        }
    }
    pub(super) fn process_unified<'a>(
        &'a mut self,
        seq: u64,
        packets: &[Option<Packet>; crate::unified_input::LANES],
        tap: &mut telemetry::Producer,
        output: &mut [f32],
        upmixed_bed: Option<&[f32]>,
    ) -> Result<Option<&'a [f32]>, String> {
        let mut sources = [(0, 0, &[][..], 0); crate::unified_input::LANES];
        let mut len = 0;
        for packet in packets.iter().flatten() {
            let raw_lease = packet.source_lease
                | if packet.discontinuity {
                    super::SOURCE_LEASE_DISCONTINUITY
                } else {
                    0
                };
            sources[len] = (packet.lane, packet.count, packet.data.as_slice(), raw_lease);
            len += 1;
        }
        match self {
            Self::Roar(RoarMode::Olr(engine)) => {
                let channels = engine.layout.labels.len();
                let frames = engine.n;
                let pcm =
                    engine.process_sources(seq, &sources[..len], Some(tap), true, upmixed_bed)?;
                for (frame, dst) in output.chunks_exact_mut(channels).enumerate() {
                    for (channel, sample) in dst.iter_mut().enumerate() {
                        *sample = pcm[channel * frames + frame];
                    }
                }
                Ok(Some(pcm))
            }
            Self::Lsac(core, stage, ..) => {
                let Self::Roar(RoarMode::Olr(engine)) = core.as_mut() else {
                    return err("Unified notebook input requires ROAR OLR");
                };
                engine.process_sources(seq, &sources[..len], Some(tap), true, upmixed_bed)?;
                if engine.last_full_discontinuity {
                    stage.reset();
                }
                let pcm = stage.process(&mut engine.output);
                let frames = output.len() / 2;
                for (frame, dst) in output.chunks_exact_mut(2).enumerate() {
                    dst.copy_from_slice(&[pcm[frame], pcm[frames + frame]]);
                }
                Ok(Some(pcm))
            }
            _ => err("Unified input requires ROAR OLR"),
        }
    }
    pub(super) fn finish(&mut self) -> Result<Vec<f32>, String> {
        match self {
            Self::Roar(_) => Ok(Vec::new()),
            Self::Lira(e, _) => e.finish(),
            Self::Lsac(core, stage, _, planar) => Ok(finish_stage(stage, planar, &core.finish()?)),
        }
    }
    pub(super) fn mapping(self) -> Mapping {
        match self {
            Self::Roar(RoarMode::Olr(mut e)) => {
                e.mapping.retires += e.states.iter().filter(|s| s.present).count() as u64;
                e.mapping.discontinuities =
                    e.discontinuities.load(std::sync::atomic::Ordering::Relaxed);
                e.mapping.resync_count = e.resync_count.load(std::sync::atomic::Ordering::Relaxed);
                e.mapping
            }
            Self::Lira(e, mut m) => {
                m.discontinuities = e.discontinuities();
                m.resync_count = e.resync_count();
                m
            }
            Self::Lsac(core, ..) => core.mapping(),
        }
    }
}

fn finish_stage(
    stage: &mut nsp_lsac_adapter::Stage,
    planar: &mut [f32],
    source: &[f32],
) -> Vec<f32> {
    let n = planar.len() / 12;
    let target = source.len() / 12 + stage.tail_frames();
    let mut out = Vec::with_capacity(target * 2);
    for chunk in source.chunks(n * 12) {
        planar.fill(0.);
        for (frame, row) in chunk.chunks_exact(12).enumerate() {
            for (channel, sample) in row.iter().enumerate() {
                planar[channel * n + frame] = *sample;
            }
        }
        let pcm = stage.process(planar);
        for i in 0..n {
            out.extend([pcm[i], pcm[n + i]]);
        }
    }
    out.extend(stage.tail());
    out.truncate(target * 2);
    out
}

pub(super) struct OutputLayout {
    pub(super) id: &'static str,
    pub(super) channels: usize,
}
