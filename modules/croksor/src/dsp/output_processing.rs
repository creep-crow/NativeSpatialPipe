//! Shared in-place output DSP, owned and executed by the Rust pool writer.
//! Port of the validated N06 algorithm; no device timing or SRC here.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Config {
    pub size: u32,
    pub version: u32,
    pub channels: u32,
    pub sample_rate: u32,
    pub bypass: u32,
    pub limiter: u32,
    pub lookahead_frames: u32,
    pub reserved: u32,
    pub master: f64,
    pub ceiling: f64,
    pub release_ms: f64,
    pub trim: [f64; 32],
    pub delay_frames: [u32; 32],
}

#[cfg(test)]
mod tests {
    use super::*;
    use nsp_lsac_adapter::loudness::{Level, Loudness};
    use std::sync::{
        Arc,
        atomic::{AtomicU64, Ordering::Relaxed},
    };

    #[test]
    fn equal_loudness_follows_hardware_and_feeds_the_limiter() {
        let endpoint_db = Arc::new(AtomicU64::new(0.0_f64.to_bits()));
        let points = [
            Level {
                spl_db: 55.0,
                low_db: 4.0,
                high_db: 0.5,
            },
            Level {
                spl_db: 75.0,
                low_db: 0.0,
                high_db: 0.0,
            },
        ];
        let cfg = Config {
            channels: 2,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 240,
            ..Config::default()
        };
        let mut processor = Processor::new(cfg).unwrap();
        let mut loudness = Loudness::new(endpoint_db.clone(), 75.0, &points).unwrap();
        let mut plain = Processor::new(cfg).unwrap();
        let tone = |amplitude: f64| -> Vec<f32> {
            (0..48000)
                .flat_map(|i| {
                    let v = (amplitude * (std::f64::consts::TAU * 315.0 * i as f64 / 48000.0).sin())
                        as f32;
                    [v, v]
                })
                .collect()
        };
        let peak = |samples: &[f32]| samples.iter().fold(0.0_f32, |p, v| p.max(v.abs()));
        let mut full = tone(0.1);
        let mut baseline = full.clone();
        loudness.process(&mut full);
        processor.process(&mut full).unwrap();
        plain.process(&mut baseline).unwrap();
        assert_eq!(full, baseline);
        endpoint_db.store((-10.0_f64).to_bits(), Relaxed);
        let mut low = tone(0.1);
        loudness.process(&mut low);
        processor.process(&mut low).unwrap();
        let db = 20.0 * f64::from(peak(&low[48000..]) / peak(&baseline[48000..])).log10();
        assert!((db - 2.0).abs() < 0.03, "{db}");
        assert!(low.chunks_exact(2).all(|frame| frame[0] == frame[1]));
        let mut hot = tone(0.72);
        loudness.process(&mut hot);
        processor.process(&mut hot).unwrap();
        assert!((peak(&hot) - 0.8).abs() < 0.001);
        endpoint_db.store(f64::NAN.to_bits(), Relaxed);
        let mut unavailable = tone(0.1);
        loudness.process(&mut unavailable);
        processor.process(&mut unavailable).unwrap();
        assert!((peak(&unavailable[80_000..]) - 0.1).abs() < 0.001);
    }
    #[test]
    fn invalid_block_does_not_mutate_pcm_or_state() {
        let mut p = Processor::new(Config {
            channels: 2,
            master: 0.5,
            ..Config::default()
        })
        .unwrap();
        let mut bad = [1., f32::NAN];
        let bits = bad.map(f32::to_bits);
        assert!(p.process(&mut bad).is_err());
        assert_eq!(bad.map(f32::to_bits), bits);
        assert_eq!(p.frame, 0);
        assert!(!p.has_input);
    }
    #[test]
    fn bypass_preserves_bits_and_has_no_history_or_tail() {
        let mut c = Config {
            channels: 2,
            bypass: 1,
            limiter: 1,
            lookahead_frames: 4800,
            ..Config::default()
        };
        c.delay_frames[0] = 48000;
        let mut p = Processor::new(c).unwrap();
        let mut pcm = [-0., f32::from_bits(0x7fc00001), 2., -2.];
        let bits = pcm.map(f32::to_bits);
        p.process(&mut pcm).unwrap();
        assert_eq!(pcm.map(f32::to_bits), bits);
        assert!(p.delay.is_empty() && p.pending.is_empty() && p.peaks.is_empty());
        p.finish();
        assert_eq!(p.drain(&mut [0.; 4]).unwrap(), 0);
        assert!(p.process(&mut pcm).is_err());
    }
    #[test]
    fn configuration_rejected_before_large_allocations() {
        assert!(
            Processor::new(Config {
                version: 2,
                ..Config::default()
            })
            .is_err()
        );
        assert!(
            Processor::new(Config {
                channels: 33,
                ..Config::default()
            })
            .is_err()
        );
        assert!(
            Processor::new(Config {
                lookahead_frames: 4801,
                ..Config::default()
            })
            .is_err()
        );
        let mut c = Config::default();
        c.delay_frames[0] = 48001;
        assert!(Processor::new(c).is_err());
    }
    #[test]
    fn lookahead_limits_transients_preserves_stereo_and_drains_exact_tail() {
        let config = Config {
            channels: 2,
            master: 4.,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 240,
            ..Config::default()
        };
        let mut p = Processor::new(config).unwrap();
        let mut pcm = vec![0.; 2000 * 2];
        for i in 0..2000 {
            let x = if i == 600 { 8. } else { 0.1 };
            pcm[2 * i] = x;
            pcm[2 * i + 1] = x * 0.25;
        }
        p.process(&mut pcm).unwrap();
        assert!(pcm[..480].iter().all(|x| *x == 0.));
        assert!(pcm.iter().all(|x| x.is_finite() && x.abs() <= 0.800001));
        for frame in pcm.chunks_exact(2) {
            assert!((frame[1] - frame[0] * 0.25).abs() < 1e-7);
        }
        // Gain begins declining before the delayed transient reaches the output.
        assert!(pcm[2 * 800] < pcm[2 * 600]);
        p.finish();
        let mut tail = vec![0.; 960];
        assert_eq!(p.drain(&mut tail).unwrap(), 240);
        assert_eq!(p.drain(&mut tail).unwrap(), 0);
    }
    #[test]
    fn lookahead_is_independent_of_process_block_boundaries() {
        let config = Config {
            channels: 2,
            master: 3.,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 240,
            ..Config::default()
        };
        let source: Vec<f32> = (0..12000)
            .map(|i| ((i as f32 * 0.17).sin()) * if i % 997 == 0 { 4. } else { 0.3 })
            .collect();
        let mut a = source.clone();
        let mut b = source;
        let mut p = Processor::new(config).unwrap();
        let mut q = Processor::new(config).unwrap();
        p.process(&mut a).unwrap();
        for chunk in b.chunks_mut(74) {
            q.process(chunk).unwrap();
        }
        assert_eq!(a, b);
    }
    static GAIN_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn live_gain_and_telemetry_report_actual_pre_limiter_signal() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(6.);
        let mut p = Processor::new(Config {
            channels: 2,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 240,
            ..Config::default()
        })
        .unwrap();
        let meter = crate::limiter_control::register(1., 0.8, 240);
        p.meter = Some(meter.clone());
        let mut pcm = vec![0.5; 48000 * 2];
        p.process(&mut pcm).unwrap();
        use std::sync::atomic::Ordering::Relaxed;
        let v = |a: &std::sync::atomic::AtomicU64| f64::from_bits(a.load(Relaxed));
        assert!((v(&meter.gain) - 6.).abs() < 1e-9);
        assert!((v(&meter.pre) - 0.5 * 10f64.powf(6. / 20.)).abs() < 1e-6);
        assert!(v(&meter.post) <= 0.800001);
        assert!(v(&meter.reduction) > 1.8);
        assert!(v(&meter.percent) > 99.);
        crate::limiter_control::set_gain(0.);
        let mut low = vec![0.01; 48000 * 2];
        p.process(&mut low).unwrap();
        assert!(p.boost_db.abs() < 1e-9);
        assert!(v(&meter.reduction) < 0.1);
    }

    #[test]
    fn cached_boost_gain_matches_direct_powf_when_steady_and_ramping() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let cfg = Config {
            channels: 2,
            master: 0.9,
            limiter: 0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let meter = crate::limiter_control::register(cfg.master, cfg.ceiling, 0);
        p.meter = Some(meter);

        // Steady 0 dB, ramp up to +6 dB, hold steady at +6 dB, ramp down to -3 dB, hold steady.
        let stages = [
            (0.0_f64, 16usize),
            (6.0, 1500),
            (6.0, 32),
            (-3.0, 2000),
            (-3.0, 32),
        ];
        let mut ref_boost_db = 0.0_f64;
        for (target, frames) in stages {
            crate::limiter_control::set_gain(target);
            let mut pcm: Vec<f32> = (0..frames * 2)
                .map(|i| (((i as f32) * 0.13).sin()) * 0.25)
                .collect();
            let input = pcm.clone();
            p.process(&mut pcm).unwrap();
            for f in 0..frames {
                ref_boost_db += (target - ref_boost_db).clamp(-12. / 2400., 12. / 2400.);
                let ref_boost = 10f64.powf(ref_boost_db / 20.);
                for ch in 0..2 {
                    let gain = cfg.master * cfg.trim[ch] * ref_boost;
                    let expected = if gain == 1. {
                        input[f * 2 + ch]
                    } else {
                        (input[f * 2 + ch] as f64 * gain) as f32
                    };
                    assert_eq!(pcm[f * 2 + ch].to_bits(), expected.to_bits());
                }
            }
            assert_eq!(p.boost_db.to_bits(), ref_boost_db.to_bits());
            assert_eq!(
                p.boost_linear.to_bits(),
                10f64.powf(ref_boost_db / 20.).to_bits()
            );
        }
        crate::limiter_control::set_gain(0.);
    }

    #[test]
    fn multichannel_delay_ring_wraps_across_process_and_drain() {
        let mut cfg = Config {
            channels: 4,
            master: 1.0,
            limiter: 0,
            ..Config::default()
        };
        cfg.delay_frames[0] = 0;
        cfg.delay_frames[1] = 3;
        cfg.delay_frames[2] = 7;
        cfg.delay_frames[3] = 11;
        let mut p = Processor::new(cfg).unwrap();

        let total_frames = 53usize;
        let input: Vec<f32> = (0..total_frames)
            .flat_map(|f| (0..4).map(move |ch| (f * 10 + ch + 1) as f32))
            .collect();
        let mut out = Vec::new();
        for chunk in input.chunks(4 * 9) {
            let mut block = chunk.to_vec();
            p.process(&mut block).unwrap();
            out.extend_from_slice(&block);
        }
        p.finish();
        let mut drained = 0usize;
        let mut tail_buf = vec![0.0f32; 4 * 5];
        loop {
            let n = p.drain(&mut tail_buf).unwrap();
            if n == 0 {
                break;
            }
            out.extend_from_slice(&tail_buf[..n * 4]);
            drained += n;
        }
        assert_eq!(drained, 11);
        assert_eq!(out.len(), (total_frames + 11) * 4);
        for f in 0..(total_frames + 11) {
            for ch in 0..4 {
                let delay = cfg.delay_frames[ch] as usize;
                let expected = if f >= delay && f - delay < total_frames {
                    input[(f - delay) * 4 + ch]
                } else {
                    0.0
                };
                assert_eq!(
                    out[f * 4 + ch].to_bits(),
                    expected.to_bits(),
                    "frame {f} ch {ch}"
                );
            }
        }
    }

    #[test]
    fn meter_window_flush_matches_per_frame_log10_and_avoids_negative_zero() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(0.);
        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 1,
            ceiling: 0.5,
            lookahead_frames: 48,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let meter = crate::limiter_control::register(cfg.master, cfg.ceiling, cfg.lookahead_frames);
        p.meter = Some(meter.clone());
        use std::sync::atomic::Ordering::Relaxed;
        let load = |a: &std::sync::atomic::AtomicU64| f64::from_bits(a.load(Relaxed));

        // Window 1: completely below ceiling -> reduction must be +0.0 (not -0.0) and 0% limited.
        let mut quiet = vec![0.1_f32; 4800 * 2];
        p.process(&mut quiet).unwrap();
        assert_eq!(load(&meter.reduction).to_bits(), 0.0_f64.to_bits());
        assert_eq!(load(&meter.max_reduction).to_bits(), 0.0_f64.to_bits());
        assert_eq!(load(&meter.percent).to_bits(), 0.0_f64.to_bits());
        assert_eq!(meter.frames.load(Relaxed), 4800);

        // Window 2: loud signal exceeding ceiling -> non-zero reduction and limited percent.
        let mut loud = vec![1.0_f32; 4800 * 2];
        p.process(&mut loud).unwrap();
        let win2_red = load(&meter.reduction);
        let win2_max = load(&meter.max_reduction);
        assert!(
            (win2_red - 6.020599913279624).abs() < 0.05,
            "unexpected reduction: {win2_red}"
        );
        assert_eq!(win2_max.to_bits(), win2_red.to_bits());
        assert!(load(&meter.percent) > 95.0);
        assert_eq!(meter.frames.load(Relaxed), 9600);

        // Window 3: quiet again -> lookahead/release tail drains during this window.
        let mut tail_quiet = vec![0.05_f32; 4800 * 2];
        p.process(&mut tail_quiet).unwrap();
        assert_eq!(load(&meter.max_reduction).to_bits(), win2_max.to_bits());
        assert_eq!(meter.frames.load(Relaxed), 14400);

        // Window 4: sustained quiet -> release has mostly recovered (e^-2 ~ 0.62 dB at start of window),
        // well below win2 peak, while max_reduction is preserved.
        let mut settled_quiet = vec![0.05_f32; 4800 * 2];
        p.process(&mut settled_quiet).unwrap();
        assert!(
            load(&meter.reduction) < 1.0 && load(&meter.reduction) < win2_red,
            "unexpected settled reduction: {}",
            load(&meter.reduction)
        );
        assert_eq!(load(&meter.max_reduction).to_bits(), win2_max.to_bits());
        assert_eq!(meter.frames.load(Relaxed), 19200);
    }

    #[test]
    fn live_gain_and_trim_updates_ramp_smoothly_without_clicks() {
        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut warmup = vec![0.5_f32; 480 * 2];
        p.process(&mut warmup).unwrap();
        assert!(warmup.iter().all(|&s| (s - 0.5).abs() < 1e-6));

        let mut next = cfg;
        next.master = 0.25;
        next.trim[0] = 1.0;
        next.trim[1] = 0.5;
        live.publish(next).unwrap();

        let mut ramp = vec![0.5_f32; 4800 * 2];
        p.process(&mut ramp).unwrap();

        // Check max frame-to-frame step is smooth (no instantaneous click).
        let mut max_step_ch0 = 0.0_f32;
        let mut max_step_ch1 = 0.0_f32;
        for f in 1..4800 {
            max_step_ch0 = max_step_ch0.max((ramp[f * 2] - ramp[(f - 1) * 2]).abs());
            max_step_ch1 = max_step_ch1.max((ramp[f * 2 + 1] - ramp[(f - 1) * 2 + 1]).abs());
        }
        assert!(max_step_ch0 < 0.002, "ch0 click step: {max_step_ch0}");
        assert!(max_step_ch1 < 0.002, "ch1 click step: {max_step_ch1}");

        // Settled values at the end of 100 ms match target master * trim.
        assert!((ramp[4799 * 2] - 0.125).abs() < 1e-5, "{}", ramp[4799 * 2]);
        assert!(
            (ramp[4799 * 2 + 1] - 0.0625).abs() < 1e-5,
            "{}",
            ramp[4799 * 2 + 1]
        );
    }

    #[test]
    fn live_delay_and_limiter_transitions_are_valid_and_bounded() {
        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut block = vec![0.4_f32; 480 * 2];
        p.process(&mut block).unwrap();

        // Enable per-channel delay and lookahead limiter live.
        let mut next = cfg;
        next.delay_frames[0] = 48;
        next.delay_frames[1] = 120;
        next.limiter = 1;
        next.ceiling = 0.3;
        next.release_ms = 25.0;
        next.lookahead_frames = 96;
        live.publish(next).unwrap();

        let mut active = vec![0.4_f32; 2400 * 2];
        p.process(&mut active).unwrap();
        assert!(active.iter().all(|s| s.is_finite()));
        // After crossfade settles, limiter enforces ceiling <= 0.3.
        assert!(
            active[1000 * 2..].iter().all(|s| s.abs() <= 0.3005),
            "limiter ceiling exceeded after live transition"
        );

        // Change delay and disable limiter live, then toggle bypass on and off.
        next.delay_frames[0] = 12;
        next.delay_frames[1] = 0;
        next.limiter = 0;
        next.lookahead_frames = 0;
        live.publish(next).unwrap();

        let mut after_limiter_off = vec![0.4_f32; 2400 * 2];
        p.process(&mut after_limiter_off).unwrap();
        assert!(after_limiter_off.iter().all(|s| s.is_finite()));
        assert!((after_limiter_off[2399 * 2] - 0.4).abs() < 1e-4);

        // Toggle bypass on live and verify smooth transition to dry signal.
        next.master = 0.2;
        next.bypass = 1;
        live.publish(next).unwrap();
        let mut bypassed = vec![0.4_f32; 1024 * 2];
        p.process(&mut bypassed).unwrap();
        assert!(bypassed.iter().all(|s| s.is_finite()));
        assert!((bypassed[1023 * 2] - 0.4).abs() < 1e-6);

        // Channel mismatch on live publish must be rejected.
        let mut bad = next;
        bad.channels = 4;
        assert!(live.publish(bad).is_err());
    }
}
impl Default for Config {
    fn default() -> Self {
        Self {
            size: std::mem::size_of::<Self>() as u32,
            version: 1,
            channels: 12,
            sample_rate: 48000,
            bypass: 0,
            limiter: 0,
            lookahead_frames: 0,
            reserved: 0,
            master: 1.,
            ceiling: 1.,
            release_ms: 50.,
            trim: [1.; 32],
            delay_frames: [0; 32],
        }
    }
}
impl Config {
    pub fn validate(&self) -> Result<(), String> {
        if self.size as usize != std::mem::size_of::<Self>()
            || self.version != 1
            || self.reserved != 0
            || !(1..=32).contains(&self.channels)
            || self.sample_rate != 48000
            || self.bypass > 1
            || self.limiter > 1
            || !self.master.is_finite()
            || !(0.0..=16.0).contains(&self.master)
            || !self.ceiling.is_finite()
            || self.ceiling <= 0.
            || self.ceiling > 1.
            || !self.release_ms.is_finite()
            || !(0.0..=10000.0).contains(&self.release_ms)
            || self.lookahead_frames > 4800
        {
            return Err("Invalid output DSP config".into());
        }
        for ch in 0..self.channels as usize {
            if !self.trim[ch].is_finite()
                || !(0.0..=16.0).contains(&self.trim[ch])
                || self.delay_frames[ch] > 48000
            {
                return Err("Invalid channel DSP config".into());
            }
        }
        Ok(())
    }
    pub fn neutral(&self) -> bool {
        self.master == 1.
            && self.limiter == 0
            && (0..self.channels as usize).all(|c| self.trim[c] == 1. && self.delay_frames[c] == 0)
    }
}
#[derive(Clone, Copy, Default)]
struct Peak {
    index: u64,
    value: f64,
}

const LIVE_MAX_DELAY_FRAMES: usize = 48_000;
const LIVE_MAX_LOOKAHEAD_FRAMES: usize = 4_800;
const GAIN_RAMP_FRAMES: f64 = 2_400.0;
const XFADE_FRAMES: u32 = 256;
const LIVE_DIRTY_BIT: u8 = 0x80;
const LIVE_INDEX_MASK: u8 = 0x03;

/// Wait-free triple-buffered parameter handoff from control thread to audio thread.
/// Audio thread never locks, allocates, or deallocates.
pub struct LiveControl {
    channels: u32,
    slots: [std::cell::UnsafeCell<Config>; 3],
    middle: std::sync::atomic::AtomicU8,
    back: std::sync::Mutex<u8>,
}

// SAFETY: Access to the three slot indices is strictly partitioned at all times:
// `back` is owned exclusively by the control thread (serialized by `back` mutex),
// `front` is owned exclusively by the audio thread (`Processor`), and `middle`
// is transferred atomically via `middle.swap()`. `Config` is `Copy + Send`.
unsafe impl Sync for LiveControl {}
unsafe impl Send for LiveControl {}

impl LiveControl {
    fn new(initial: Config) -> Self {
        Self {
            channels: initial.channels,
            slots: [
                std::cell::UnsafeCell::new(initial),
                std::cell::UnsafeCell::new(initial),
                std::cell::UnsafeCell::new(initial),
            ],
            middle: std::sync::atomic::AtomicU8::new(1),
            back: std::sync::Mutex::new(2),
        }
    }

    pub fn publish(&self, config: Config) -> Result<(), String> {
        config.validate()?;
        if config.channels != self.channels {
            return Err("Live DSP channel mismatch".into());
        }
        let mut back = self.back.lock().unwrap_or_else(|e| e.into_inner());
        let idx = *back as usize;
        // SAFETY: `idx` is exclusively owned by the control thread while holding `back`.
        unsafe {
            *self.slots[idx].get() = config;
        }
        let prev = self
            .middle
            .swap(LIVE_DIRTY_BIT | *back, std::sync::atomic::Ordering::AcqRel);
        *back = prev & LIVE_INDEX_MASK;
        Ok(())
    }

    #[inline]
    fn poll(&self, front: &mut u8) -> Option<Config> {
        if (self.middle.load(std::sync::atomic::Ordering::Acquire) & LIVE_DIRTY_BIT) == 0 {
            return None;
        }
        let prev = self
            .middle
            .swap(*front, std::sync::atomic::Ordering::AcqRel);
        *front = prev & LIVE_INDEX_MASK;
        // SAFETY: `*front` is now exclusively owned by the audio thread.
        Some(unsafe { *self.slots[*front as usize].get() })
    }
}

pub struct Processor {
    meter: Option<std::sync::Arc<crate::limiter_control::Meter>>,
    live: Option<std::sync::Arc<LiveControl>>,
    live_front: u8,
    boost_db: f64,
    boost_linear: f64,
    current_master: f64,
    master_step: f64,
    current_trim: [f64; 32],
    trim_step: [f64; 32],
    bypass_mix: f64,
    target_bypass_mix: f64,
    prev_delay_frames: [u32; 32],
    delay_xfade_left: u32,
    delay_valid_frames: u64,
    prev_lookahead: u32,
    lookahead_xfade_left: u32,
    pending_valid_frames: u64,
    attack: f64,
    limit_threshold: f64,
    pre_peak: f64,
    post_peak: f64,
    peak_hold: f64,
    max_reduction: f64,
    window_frames: u64,
    limited_frames: u64,
    window_min_envelope: f64,
    config: Config,
    delay: Vec<f32>,
    pending: Vec<f32>,
    peaks: Vec<Peak>,
    max_delay: u32,
    lookahead: u32,
    frame: u64,
    peak_head: usize,
    peak_count: usize,
    envelope: f64,
    release: f64,
    finishing: bool,
    tail_left: u32,
    has_input: bool,
    master_is_ceiling: bool,
}
impl Processor {
    pub fn new(config: Config) -> Result<Self, String> {
        config.validate()?;
        let channels = config.channels as usize;
        let max_delay = if config.bypass != 0 {
            0
        } else {
            *config.delay_frames[..channels].iter().max().unwrap()
        };
        let lookahead = if config.limiter != 0 && config.bypass == 0 {
            config.lookahead_frames
        } else {
            0
        };
        let bypass_mix = if config.bypass != 0 { 1.0 } else { 0.0 };
        Ok(Self {
            meter: None,
            live: None,
            live_front: 0,
            boost_db: 0.,
            boost_linear: 1.,
            current_master: config.master,
            master_step: 0.,
            current_trim: config.trim,
            trim_step: [0.; 32],
            bypass_mix,
            target_bypass_mix: bypass_mix,
            prev_delay_frames: config.delay_frames,
            delay_xfade_left: 0,
            delay_valid_frames: 0,
            prev_lookahead: lookahead,
            lookahead_xfade_left: 0,
            pending_valid_frames: 0,
            attack: (-1f64 / (0.001 * 48000.)).exp(),
            limit_threshold: 10f64.powf(-0.1 / 20.),
            pre_peak: 0.,
            post_peak: 0.,
            peak_hold: 0.,
            max_reduction: 0.,
            window_frames: 0,
            limited_frames: 0,
            window_min_envelope: 1.,
            config,
            delay: vec![
                0.;
                if max_delay == 0 {
                    0
                } else {
                    (max_delay as usize + 1) * channels
                }
            ],
            pending: vec![
                0.;
                if lookahead == 0 {
                    0
                } else {
                    (lookahead as usize + 1) * channels
                }
            ],
            peaks: vec![
                Peak::default();
                if config.limiter != 0 && config.bypass == 0 {
                    lookahead as usize + 1
                } else {
                    0
                }
            ],
            max_delay,
            lookahead,
            frame: 0,
            peak_head: 0,
            peak_count: 0,
            envelope: 1.,
            release: if config.release_ms == 0. {
                0.
            } else {
                (-1.0 / (config.release_ms * 0.001 * 48000.)).exp()
            },
            finishing: false,
            tail_left: 0,
            has_input: false,
            master_is_ceiling: false,
        })
    }

    /// Pre-allocates full live ring capacity on the control thread and returns
    /// the wait-free `LiveControl` handle used to push DSP updates while running.
    pub fn attach_live_control(&mut self) -> std::sync::Arc<LiveControl> {
        let channels = self.channels();
        let delay_needed = (LIVE_MAX_DELAY_FRAMES + 1) * channels;
        if self.delay.len() < delay_needed {
            self.delay.resize(delay_needed, 0.);
        }
        let pending_needed = (LIVE_MAX_LOOKAHEAD_FRAMES + 1) * channels;
        if self.pending.len() < pending_needed {
            self.pending.resize(pending_needed, 0.);
        }
        let peaks_needed = LIVE_MAX_LOOKAHEAD_FRAMES + 1;
        if self.peaks.len() < peaks_needed {
            self.peaks.resize(peaks_needed, Peak::default());
        }
        let control = std::sync::Arc::new(LiveControl::new(self.config));
        self.live = Some(std::sync::Arc::clone(&control));
        self.live_front = 0;
        control
    }

    fn is_settled(&self) -> bool {
        if self.current_master != self.config.master
            || self.bypass_mix != self.target_bypass_mix
            || self.delay_xfade_left != 0
            || self.lookahead_xfade_left != 0
        {
            return false;
        }
        let channels = self.channels();
        for ch in 0..channels {
            if self.current_trim[ch] != self.config.trim[ch] {
                return false;
            }
        }
        true
    }

    fn poll_live_config(&mut self) {
        let Some(live) = self.live.as_ref() else {
            return;
        };
        let Some(next) = live.poll(&mut self.live_front) else {
            return;
        };
        self.apply_live_config(next);
    }

    fn apply_live_config(&mut self, mut next: Config) {
        let channels = self.channels();
        let delay_cap = if self.delay.is_empty() {
            0
        } else {
            (self.delay.len() / channels).saturating_sub(1) as u32
        };
        let lookahead_cap = if self.pending.is_empty() {
            0
        } else {
            (self.pending.len() / channels).saturating_sub(1) as u32
        };
        for delay in next.delay_frames.iter_mut().take(channels) {
            *delay = (*delay).min(delay_cap);
        }
        next.lookahead_frames = next.lookahead_frames.min(lookahead_cap);

        let was_bypassed = self.config.bypass != 0;
        let now_bypassed = next.bypass != 0;
        if was_bypassed != now_bypassed {
            self.target_bypass_mix = if now_bypassed { 1.0 } else { 0.0 };
            if was_bypassed && !now_bypassed {
                // Entering active DSP from full bypass: zero-bound delay/lookahead history.
                self.delay_valid_frames = 0;
                self.pending_valid_frames = 0;
                self.peak_head = 0;
                self.peak_count = 0;
                self.envelope = 1.0;
            }
        }

        if next.master != self.current_master {
            self.master_step = ((next.master - self.current_master).abs() / GAIN_RAMP_FRAMES)
                .max(1.0 / GAIN_RAMP_FRAMES);
        }
        for ch in 0..channels {
            if next.trim[ch] != self.current_trim[ch] {
                self.trim_step[ch] = ((next.trim[ch] - self.current_trim[ch]).abs()
                    / GAIN_RAMP_FRAMES)
                    .max(1.0 / GAIN_RAMP_FRAMES);
            }
        }

        let mut delay_changed = false;
        for ch in 0..channels {
            if next.delay_frames[ch] != self.config.delay_frames[ch] {
                delay_changed = true;
                break;
            }
        }
        if delay_changed && !now_bypassed {
            self.prev_delay_frames = self.config.delay_frames;
            self.delay_xfade_left = XFADE_FRAMES;
        }

        let new_max_delay = if now_bypassed {
            0
        } else {
            *next.delay_frames[..channels].iter().max().unwrap_or(&0)
        };
        let new_lookahead = if next.limiter != 0 && !now_bypassed {
            next.lookahead_frames
        } else {
            0
        };
        if new_lookahead != self.lookahead || next.limiter != self.config.limiter {
            self.prev_lookahead = self.lookahead;
            self.lookahead_xfade_left = XFADE_FRAMES;
            self.peak_head = 0;
            self.peak_count = 0;
            if next.limiter == 0 {
                self.envelope = 1.0;
            }
        }

        self.max_delay = new_max_delay;
        self.lookahead = new_lookahead;
        self.release = if next.release_ms == 0. {
            0.
        } else {
            (-1.0 / (next.release_ms * 0.001 * 48000.)).exp()
        };
        self.config = next;
    }

    pub fn enable_live_control(&mut self, master_is_ceiling: bool) {
        self.master_is_ceiling = master_is_ceiling;
        if self.config.limiter == 0 || self.config.bypass != 0 {
            return;
        }
        let enabled = std::env::var_os("LOCALAPPDATA").is_some_and(|p| {
            std::path::PathBuf::from(p)
                .join("NativeSpatialPipe/dsp-ab/enabled")
                .is_file()
        });
        if enabled || master_is_ceiling {
            self.meter = Some(crate::limiter_control::register(
                self.config.master,
                self.config.ceiling,
                self.lookahead,
            ));
        }
    }
    pub fn channels(&self) -> usize {
        self.config.channels as usize
    }
    pub fn process(&mut self, samples: &mut [f32]) -> Result<(), String> {
        if self.finishing {
            return Err("Input finished".into());
        }
        self.poll_live_config();
        let channels = self.channels();
        if !samples.len().is_multiple_of(channels) {
            return Err("Invalid output block".into());
        }
        let frames = samples.len() / channels;
        if self.frame.checked_add(frames as u64).is_none() {
            return Err("Frame overflow".into());
        }
        let settled = self.is_settled();
        if (self.config.bypass != 0 && self.bypass_mix == 1.0)
            || (self.config.neutral() && settled && self.live.is_none())
        {
            self.frame += frames as u64;
            self.has_input |= frames > 0;
            return Ok(());
        }
        let max_master = self.current_master.max(self.config.master);
        for (i, &s) in samples.iter().enumerate() {
            let ch = i % channels;
            let max_trim = self.current_trim[ch].max(self.config.trim[ch]);
            let value = (s as f64) * max_master * max_trim;
            if !s.is_finite() || !value.is_finite() || value.abs() > f32::MAX as f64 {
                return Err("Invalid output sample".into());
            }
        }
        self.has_input |= frames > 0;
        self.process_unchecked(samples);
        Ok(())
    }
    pub(crate) fn report_adapter_gain(&self, gains_db: [f64; 2]) {
        if let Some(meter) = &self.meter {
            for (field, gain) in meter.loudness_gain.iter().zip(gains_db) {
                field.store(gain.to_bits(), std::sync::atomic::Ordering::Relaxed);
            }
        }
    }
    fn process_unchecked(&mut self, samples: &mut [f32]) {
        let channels = self.channels();
        let requested = if self.meter.is_some() {
            crate::limiter_control::gain()
        } else {
            0.
        };
        let target_boost = if self.master_is_ceiling {
            requested.min(0.)
        } else {
            requested
        };
        let use_delay_ring = !self.delay.is_empty();
        let delay_len = if use_delay_ring {
            self.delay.len() / channels
        } else {
            1
        };
        let mut delay_write = if !use_delay_ring {
            0
        } else {
            (self.frame % delay_len as u64) as usize
        };
        let use_pending_ring = !self.pending.is_empty();
        let pending_len = if use_pending_ring {
            self.pending.len() / channels
        } else {
            1
        };
        let bypass_step = 1.0 / XFADE_FRAMES as f64;
        for output in samples.chunks_exact_mut(channels) {
            let mut dry = [0f32; 32];
            let crossfading_bypass =
                self.bypass_mix != self.target_bypass_mix || self.bypass_mix > 0.0;
            if crossfading_bypass {
                dry[..channels].copy_from_slice(output);
            }
            if self.boost_db != target_boost {
                self.boost_db += (target_boost - self.boost_db).clamp(-12. / 2400., 12. / 2400.);
                self.boost_linear = 10f64.powf(self.boost_db / 20.);
            }
            if self.current_master != self.config.master {
                let delta = self.config.master - self.current_master;
                if delta.abs() <= self.master_step {
                    self.current_master = self.config.master;
                } else {
                    self.current_master += delta.clamp(-self.master_step, self.master_step);
                }
            }
            let boost = self.boost_linear;
            let mut aligned = [0f32; 32];
            let mut peak = 0f64;
            if !use_delay_ring {
                for ch in 0..channels {
                    if self.current_trim[ch] != self.config.trim[ch] {
                        let delta = self.config.trim[ch] - self.current_trim[ch];
                        if delta.abs() <= self.trim_step[ch] {
                            self.current_trim[ch] = self.config.trim[ch];
                        } else {
                            self.current_trim[ch] +=
                                delta.clamp(-self.trim_step[ch], self.trim_step[ch]);
                        }
                    }
                    let gain = self.current_master * self.current_trim[ch] * boost;
                    let value = if gain == 1. {
                        output[ch]
                    } else {
                        (output[ch] as f64 * gain) as f32
                    };
                    aligned[ch] = value;
                    peak = peak.max((value as f64).abs());
                }
            } else {
                let write_base = delay_write * channels;
                let xfade_active = self.delay_xfade_left > 0;
                let xfade_t = if xfade_active {
                    (XFADE_FRAMES - self.delay_xfade_left + 1) as f64 / XFADE_FRAMES as f64
                } else {
                    1.0
                };
                for ch in 0..channels {
                    if self.current_trim[ch] != self.config.trim[ch] {
                        let delta = self.config.trim[ch] - self.current_trim[ch];
                        if delta.abs() <= self.trim_step[ch] {
                            self.current_trim[ch] = self.config.trim[ch];
                        } else {
                            self.current_trim[ch] +=
                                delta.clamp(-self.trim_step[ch], self.trim_step[ch]);
                        }
                    }
                    let gain = self.current_master * self.current_trim[ch] * boost;
                    let value = if gain == 1. {
                        output[ch]
                    } else {
                        (output[ch] as f64 * gain) as f32
                    };
                    self.delay[write_base + ch] = value;
                    let delay = self.config.delay_frames[ch] as usize;
                    let new_sample = if delay as u64 > self.delay_valid_frames {
                        0.0
                    } else {
                        let read = if delay_write >= delay {
                            delay_write - delay
                        } else {
                            delay_write + delay_len - delay
                        };
                        self.delay[read * channels + ch]
                    };
                    let delayed = if xfade_active
                        && self.prev_delay_frames[ch] != self.config.delay_frames[ch]
                    {
                        let old_delay = self.prev_delay_frames[ch] as usize;
                        let old_sample = if old_delay as u64 > self.delay_valid_frames {
                            0.0
                        } else {
                            let read = if delay_write >= old_delay {
                                delay_write - old_delay
                            } else {
                                delay_write + delay_len - old_delay
                            };
                            self.delay[read * channels + ch]
                        };
                        ((old_sample as f64) * (1.0 - xfade_t) + (new_sample as f64) * xfade_t)
                            as f32
                    } else {
                        new_sample
                    };
                    aligned[ch] = delayed;
                    peak = peak.max((delayed as f64).abs());
                }
                if xfade_active {
                    self.delay_xfade_left -= 1;
                }
                self.delay_valid_frames = self.delay_valid_frames.saturating_add(1);
                delay_write += 1;
                if delay_write == delay_len {
                    delay_write = 0;
                }
            }
            if use_pending_ring
                && (self.lookahead > 0 || self.lookahead_xfade_left > 0 || self.live.is_some())
            {
                let write = (self.frame % pending_len as u64) as usize * channels;
                self.pending[write..write + channels].copy_from_slice(&aligned[..channels]);
            }
            let la_xfade_active = self.lookahead_xfade_left > 0;
            let la_t = if la_xfade_active {
                (XFADE_FRAMES - self.lookahead_xfade_left + 1) as f64 / XFADE_FRAMES as f64
            } else {
                1.0
            };
            if self.config.limiter == 0 {
                if la_xfade_active && use_pending_ring && self.prev_lookahead > 0 {
                    let prev_la = self.prev_lookahead as u64;
                    if self.pending_valid_frames >= prev_la {
                        let old_read =
                            ((self.frame - prev_la) % pending_len as u64) as usize * channels;
                        for ch in 0..channels {
                            let old_s = self.pending[old_read + ch] as f64;
                            let new_s = aligned[ch] as f64;
                            output[ch] = (old_s * (1.0 - la_t) + new_s * la_t) as f32;
                        }
                    } else {
                        for ch in 0..channels {
                            output[ch] = (aligned[ch] as f64 * la_t) as f32;
                        }
                    }
                } else {
                    output.copy_from_slice(&aligned[..channels]);
                }
            } else {
                let oldest = self.frame.saturating_sub(self.lookahead as u64);
                while self.peak_count > 0 && self.peaks[self.peak_head].index < oldest {
                    self.peak_head = (self.peak_head + 1) % self.peaks.len();
                    self.peak_count -= 1;
                }
                while self.peak_count > 0 {
                    let back = (self.peak_head + self.peak_count - 1) % self.peaks.len();
                    if self.peaks[back].value > peak {
                        break;
                    }
                    self.peak_count -= 1;
                }
                let next = (self.peak_head + self.peak_count) % self.peaks.len();
                self.peaks[next] = Peak {
                    index: self.frame,
                    value: peak,
                };
                self.peak_count += 1;
                let maximum = self.peaks[self.peak_head].value;
                let target = if maximum > self.config.ceiling {
                    self.config.ceiling / maximum
                } else {
                    1.
                };
                self.envelope = if self.lookahead > 0 && target < self.envelope {
                    target + self.attack * (self.envelope - target)
                } else {
                    target.min(self.release * self.envelope + (1. - self.release))
                };
                if self.lookahead > 0 {
                    if self.pending_valid_frames < self.lookahead as u64 {
                        output.fill(0.);
                    } else {
                        let read = ((self.frame - self.lookahead as u64) % pending_len as u64)
                            as usize
                            * channels;
                        let delayed_peak = self.pending[read..read + channels]
                            .iter()
                            .map(|x| (*x as f64).abs())
                            .fold(0f64, f64::max);
                        self.envelope = self
                            .envelope
                            .min(self.config.ceiling / delayed_peak.max(self.config.ceiling));
                        for (ch, (out, &pending_sample)) in output
                            .iter_mut()
                            .zip(&self.pending[read..read + channels])
                            .enumerate()
                        {
                            let new_s = pending_sample as f64 * self.envelope;
                            if la_xfade_active {
                                let old_s = if self.prev_lookahead == 0 {
                                    aligned[ch] as f64 * self.envelope
                                } else if self.pending_valid_frames >= self.prev_lookahead as u64 {
                                    let old_read = ((self.frame - self.prev_lookahead as u64)
                                        % pending_len as u64)
                                        as usize
                                        * channels;
                                    self.pending[old_read + ch] as f64 * self.envelope
                                } else {
                                    0.0
                                };
                                *out = (old_s * (1.0 - la_t) + new_s * la_t) as f32;
                            } else {
                                *out = new_s as f32;
                            }
                        }
                    }
                } else {
                    for ch in 0..channels {
                        let new_s = aligned[ch] as f64 * self.envelope;
                        if la_xfade_active && use_pending_ring && self.prev_lookahead > 0 {
                            let old_s = if self.pending_valid_frames >= self.prev_lookahead as u64 {
                                let old_read = ((self.frame - self.prev_lookahead as u64)
                                    % pending_len as u64)
                                    as usize
                                    * channels;
                                self.pending[old_read + ch] as f64 * self.envelope
                            } else {
                                0.0
                            };
                            output[ch] = (old_s * (1.0 - la_t) + new_s * la_t) as f32;
                        } else {
                            output[ch] = new_s as f32;
                        }
                    }
                }
            }
            if la_xfade_active {
                self.lookahead_xfade_left -= 1;
            }
            if use_pending_ring {
                self.pending_valid_frames = self.pending_valid_frames.saturating_add(1);
            }
            if crossfading_bypass {
                let delta = self.target_bypass_mix - self.bypass_mix;
                if delta.abs() <= bypass_step {
                    self.bypass_mix = self.target_bypass_mix;
                } else {
                    self.bypass_mix += delta.clamp(-bypass_step, bypass_step);
                }
                let mix = self.bypass_mix;
                for ch in 0..channels {
                    output[ch] =
                        ((output[ch] as f64) * (1.0 - mix) + (dry[ch] as f64) * mix) as f32;
                }
            }
            if let Some(m) = self.meter.as_ref() {
                self.pre_peak = self.pre_peak.max(peak);
                self.peak_hold = self.peak_hold.max(peak);
                self.post_peak = self.post_peak.max(
                    output
                        .iter()
                        .map(|x| (*x as f64).abs())
                        .fold(0f64, f64::max),
                );
                self.window_min_envelope = self.window_min_envelope.min(self.envelope);
                self.window_frames += 1;
                if self.envelope < self.limit_threshold {
                    self.limited_frames += 1;
                }
                if self.window_frames >= 4800 {
                    let window_reduction =
                        (-20. * self.window_min_envelope.max(1e-12).log10()).max(0.0);
                    self.max_reduction = self.max_reduction.max(window_reduction);
                    use std::sync::atomic::Ordering::Relaxed;
                    for (dst, v) in [
                        (&m.gain, self.boost_db),
                        (&m.pre, self.pre_peak),
                        (&m.post, self.post_peak),
                        (&m.hold, self.peak_hold),
                        (&m.reduction, window_reduction),
                        (&m.max_reduction, self.max_reduction),
                        (
                            &m.percent,
                            100. * self.limited_frames as f64 / self.window_frames as f64,
                        ),
                    ] {
                        dst.store(v.to_bits(), Relaxed);
                    }
                    m.frames.store(self.frame + 1, Relaxed);
                    self.window_frames = 0;
                    self.limited_frames = 0;
                    self.pre_peak = 0.;
                    self.post_peak = 0.;
                    self.window_min_envelope = 1.;
                }
            }
            self.frame += 1;
        }
    }
    pub fn finish(&mut self) {
        if !self.finishing {
            self.finishing = true;
            self.tail_left = if self.has_input {
                self.max_delay + self.lookahead
            } else {
                0
            };
        }
    }
    pub fn drain(&mut self, output: &mut [f32]) -> Result<usize, String> {
        if !self.finishing {
            return Err("Input not finished".into());
        }
        let channels = self.channels();
        if output.is_empty() || !output.len().is_multiple_of(channels) {
            return Err("Invalid output block".into());
        }
        let frames = (output.len() / channels).min(self.tail_left as usize);
        if self.frame.checked_add(frames as u64).is_none() {
            return Err("Frame overflow".into());
        }
        let samples = &mut output[..frames * channels];
        samples.fill(0.);
        self.process_unchecked(samples);
        self.tail_left -= frames as u32;
        Ok(frames)
    }
}

// Diagnostic/control API uses the same Rust implementation as the pool writer.
// Normal playback constructs Processor internally and does not call these per block.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_output_dsp_create(config: *const Config) -> *mut std::ffi::c_void {
    std::panic::catch_unwind(|| {
        if config.is_null() {
            return std::ptr::null_mut();
        }
        Processor::new(unsafe { *config })
            .map(|p| Box::into_raw(Box::new(p)).cast())
            .unwrap_or(std::ptr::null_mut())
    })
    .unwrap_or(std::ptr::null_mut())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_output_dsp_process(
    handle: *mut std::ffi::c_void,
    op: u32,
    pcm: *mut f32,
    frames: u32,
    channels: u32,
    written: *mut u32,
) -> i32 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if handle.is_null() || pcm.is_null() || written.is_null() || frames == 0 || op > 1 {
            return -22;
        }
        let p = unsafe { &mut *handle.cast::<Processor>() };
        if channels as usize != p.channels() {
            return -22;
        }
        let Some(len) = (frames as usize).checked_mul(channels as usize) else {
            return -22;
        };
        if len > isize::MAX as usize / std::mem::size_of::<f32>() {
            return -22;
        }
        let samples = unsafe { std::slice::from_raw_parts_mut(pcm, len) };
        let result = if op == 0 {
            p.process(samples).map(|_| frames as usize)
        } else {
            p.finish();
            p.drain(samples)
        };
        match result {
            Ok(n) => {
                unsafe { *written = n as u32 };
                0
            }
            Err(_) => -1,
        }
    }))
    .unwrap_or(-1000)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_output_dsp_destroy(handle: *mut std::ffi::c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<Processor>()) });
    }
}
