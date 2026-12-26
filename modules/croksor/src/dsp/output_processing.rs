//! Shared in-place output DSP, owned and executed by the Rust pool writer.
//! Port of the validated N06 algorithm; no device timing or SRC here.
pub const MAX_EQ_BANDS: usize = 16;
pub const MAX_EQ_STAGES_PER_CHANNEL: usize = MAX_EQ_BANDS * 2;
pub const MAX_EQ_TAIL_FRAMES: u32 = 4800;
pub const CONFIG_ABI_VERSION: u32 = 2;

pub const EQ_FILTER_PK: u32 = 0;
pub const EQ_FILTER_LS: u32 = 1;
pub const EQ_FILTER_HS: u32 = 2;
pub const EQ_FILTER_LP: u32 = 3;
pub const EQ_FILTER_HP: u32 = 4;
pub const EQ_FILTER_NO: u32 = 5;
pub const EQ_FILTER_AP: u32 = 6;

#[repr(C)]
#[derive(Clone, Copy, PartialEq)]
pub struct EqBand {
    pub enabled: u32,
    pub filter_type: u32,
    pub frequency_hz: f64,
    pub gain_db: f64,
    pub q: f64,
}

impl Default for EqBand {
    fn default() -> Self {
        Self {
            enabled: 0,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 0.0,
            gain_db: 0.0,
            q: 0.0,
        }
    }
}

impl EqBand {
    pub fn validate(&self) -> Result<(), String> {
        if self.enabled > 1
            || self.filter_type > EQ_FILTER_AP
            || !self.frequency_hz.is_finite()
            || !(10.0..=23900.0).contains(&self.frequency_hz)
            || !self.gain_db.is_finite()
            || !(-24.0..=24.0).contains(&self.gain_db)
            || !self.q.is_finite()
            || !(0.1..=30.0).contains(&self.q)
        {
            return Err("Invalid EQ band config".into());
        }
        Ok(())
    }

    pub fn tail_frames(&self, sample_rate: u32) -> u32 {
        if self.enabled == 0 {
            return 0;
        }
        if self.filter_type <= EQ_FILTER_HS && self.gain_db == 0.0 {
            return 0;
        }
        let sr = sample_rate as f64;
        let f_eff = self.frequency_hz.min(sr * 0.5 - self.frequency_hz).max(1.0);
        let q_eff = self.q.max(0.5 / self.q) * (1.0 + self.gain_db.abs() / 8.0);
        let raw = ((14.0 * q_eff * sr) / (std::f64::consts::PI * f_eff)).ceil();
        raw.clamp(16.0, MAX_EQ_TAIL_FRAMES as f64) as u32
    }
}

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
    pub eq_enabled: u32,
    pub eq_global_count: u32,
    pub eq_preamp_db: f64,
    pub eq_global_bands: [EqBand; MAX_EQ_BANDS],
    pub eq_channel_counts: [u32; 32],
    pub eq_channel_bands: [[EqBand; MAX_EQ_BANDS]; 32],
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
        assert_eq!(std::mem::size_of::<Config>(), 17480);
        assert!(
            Processor::new(Config {
                version: 1,
                ..Config::default()
            })
            .is_err()
        );
        assert!(
            Processor::new(Config {
                version: 3,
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
        // The 0.1 -> 1.0 step discontinuity produces a genuine 4x intersample Gibbs overshoot
        // above 1.0 (~6.9 dB peak reduction vs 6.02 dB steady-state DC).
        let mut loud = vec![1.0_f32; 4800 * 2];
        p.process(&mut loud).unwrap();
        let win2_red = load(&meter.reduction);
        let win2_max = load(&meter.max_reduction);
        assert!(
            win2_red > 6.0 && win2_red < 7.2,
            "unexpected reduction: {win2_red}"
        );
        assert_eq!(win2_max.to_bits(), win2_red.to_bits());
        assert!(load(&meter.percent) > 95.0);
        assert_eq!(meter.frames.load(Relaxed), 9600);

        // Window 3: quiet again -> lookahead/release tail drains during this window.
        // The 1.0 -> 0.05 step (0.95) is slightly larger than Window 2's 0.1 -> 1.0 step (0.90),
        // so linear-phase 4x true-peak pre-ringing can slightly raise max_reduction here.
        let mut tail_quiet = vec![0.05_f32; 4800 * 2];
        p.process(&mut tail_quiet).unwrap();
        let win3_max = load(&meter.max_reduction);
        assert!(win3_max >= win2_max);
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
        assert_eq!(load(&meter.max_reduction).to_bits(), win3_max.to_bits());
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

    #[test]
    fn default_config_enables_limiter_for_multilane_peaks_and_preserves_unity_gain_below_ceiling() {
        let cfg = Config::default();
        assert_eq!(cfg.limiter, 1);
        assert!(cfg.ceiling > 0.0 && cfg.ceiling < 1.0);
        assert_eq!(cfg.lookahead_frames, 48);
        assert!(!cfg.neutral());

        let mut p = Processor::new(cfg).unwrap();
        // Single-lane nominal audio below ceiling passes at exact unity gain after lookahead delay.
        let lookahead = cfg.lookahead_frames as usize;
        let channels = cfg.channels as usize;
        let mut nominal = vec![0.5_f32; 480 * channels];
        p.process(&mut nominal).unwrap();
        assert!(
            nominal[..lookahead * channels].iter().all(|&s| s == 0.0),
            "expected zero-padded lookahead lead-in"
        );
        assert!(
            nominal[lookahead * channels..]
                .iter()
                .all(|&s| s == 0.5_f32),
            "expected unity gain below ceiling after lookahead delay"
        );

        // Multi-lane linearly summed peaks exceeding 0 dBFS stay within ceiling / [-1.0, 1.0].
        let mut multilane = vec![0.0_f32; 480 * channels];
        for lane in 0..4 {
            for sample in &mut multilane {
                *sample += 0.6_f32 + lane as f32 * 0.01;
            }
        }
        p.process(&mut multilane).unwrap();
        assert!(
            multilane.iter().all(|&s| s.is_finite()
                && s.abs() <= (cfg.ceiling as f32) + 1e-6
                && s.abs() <= 1.0)
        );
        let peak = multilane.iter().fold(0.0_f32, |acc, &v| acc.max(v.abs()));
        assert!(
            (peak - cfg.ceiling as f32).abs() < 1e-5,
            "expected peak near ceiling {}, got {peak}",
            cfg.ceiling
        );

        // Loudness-boosted peaks under default limiter config stay within [-1.0, 1.0].
        let endpoint_db = Arc::new(AtomicU64::new((-10.0_f64).to_bits()));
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
        let mut loudness = Loudness::new(endpoint_db, 75.0, &points).unwrap();
        let stereo_cfg = Config {
            channels: 2,
            ..Config::default()
        };
        let mut stereo_proc = Processor::new(stereo_cfg).unwrap();
        let mut boosted: Vec<f32> = (0..4800)
            .flat_map(|i| {
                let v = (0.9 * (std::f64::consts::TAU * 315.0 * i as f64 / 48000.0).sin()) as f32;
                [v, v]
            })
            .collect();
        loudness.process(&mut boosted);
        stereo_proc.process(&mut boosted).unwrap();
        assert!(boosted.iter().all(|&s| s.is_finite()
            && s.abs() <= (stereo_cfg.ceiling as f32) + 1e-6
            && s.abs() <= 1.0));
    }

    #[test]
    fn default_lookahead_controls_12khz_intersample_peaks_and_smooths_step_transients() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(0.);

        let cfg = Config {
            channels: 2,
            ..Config::default()
        };
        assert_eq!(cfg.lookahead_frames, 48);
        let meter = crate::limiter_control::register(cfg.master, cfg.ceiling, cfg.lookahead_frames);
        let mut p = Processor::new(cfg).unwrap();
        p.meter = Some(meter);
        assert!(p.use_true_peak);
        assert_eq!(p.smooth_len, 43);
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));

        // 12 kHz 0.99 sample-peak cosine at 45 deg phase (intersample true peak = 0.99 * sqrt(2) = +2.92 dBTP).
        let frames = 2048usize;
        let mut cos12k = Vec::with_capacity(frames * 2);
        for n in 0..frames {
            let s = (0.99
                * std::f64::consts::SQRT_2
                * (std::f64::consts::FRAC_PI_2 * n as f64 + std::f64::consts::FRAC_PI_4).cos())
                as f32;
            cos12k.push(s);
            cos12k.push(s);
        }
        p.process(&mut cos12k).unwrap();
        let mut hist = [0.0_f64; TRUE_PEAK_TAPS_PER_PHASE];
        let mut onset_tp = 0.0_f64;
        let mut steady_tp = 0.0_f64;
        for f in 0..frames {
            let tp = true_peak_4x_sample(&mut hist, cos12k[f * 2] as f64);
            onset_tp = onset_tp.max(tp);
            if f >= 512 {
                steady_tp = steady_tp.max(tp);
            }
        }
        let onset_dbtp = 20.0 * onset_tp.log10();
        let steady_dbtp = 20.0 * steady_tp.log10();
        assert!(
            onset_dbtp <= -0.075,
            "default 12 kHz onset true peak exceeded -0.075 dBTP: {onset_dbtp:.4} dBTP"
        );
        assert!(
            steady_dbtp <= -0.085,
            "default 12 kHz steady-state true peak exceeded -0.085 dBTP: {steady_dbtp:.4} dBTP"
        );

        // 1 kHz step transient (0.5 -> 2.0): smooth gain steps <= 0.24 dB/sample and <= -0.09 dBTP peak.
        let mut step_proc = Processor::new(cfg).unwrap();
        let step_frame = 480usize;
        let total = 1440usize;
        let mut raw = Vec::with_capacity(total);
        let mut step_pcm = Vec::with_capacity(total * 2);
        for n in 0..total {
            let amp = if n < step_frame { 0.5 } else { 2.0 };
            let s = (amp * (std::f64::consts::TAU * 1000.0 * n as f64 / 48000.0).sin()) as f32;
            raw.push(s);
            step_pcm.push(s);
            step_pcm.push(s);
        }
        step_proc.process(&mut step_pcm).unwrap();
        let mut hist_step = [0.0_f64; TRUE_PEAK_TAPS_PER_PHASE];
        let mut step_tp = 0.0_f64;
        let mut prev_gain: Option<f64> = None;
        let mut max_step_db = 0.0_f64;
        let lookahead = cfg.lookahead_frames as usize;
        for f in 0..total {
            let out = step_pcm[f * 2] as f64;
            step_tp = step_tp.max(true_peak_4x_sample(&mut hist_step, out));
            if f >= lookahead {
                let inp = raw[f - lookahead] as f64;
                if inp.abs() > 0.05 {
                    let gain = (out / inp).abs();
                    if let Some(prev) = prev_gain
                        && gain > 0.0
                        && prev > 0.0
                    {
                        max_step_db = max_step_db.max((20.0 * (gain / prev).log10()).abs());
                    }
                    prev_gain = Some(gain);
                } else {
                    prev_gain = None;
                }
            }
        }
        let step_dbtp = 20.0 * step_tp.log10();
        assert!(
            step_dbtp <= -0.085,
            "1 kHz step transient true peak exceeded ceiling: {step_dbtp:.4} dBTP"
        );
        assert!(
            max_step_db <= 0.24,
            "1 kHz step transient gain step exceeded 0.24 dB/sample: {max_step_db:.4} dB"
        );

        // Explicit lookahead_frames: 0 preserves 0-frame delay and linked-sample-peak telemetry.
        let zero_cfg = Config {
            channels: 2,
            lookahead_frames: 0,
            ..Config::default()
        };
        let zero_meter = crate::limiter_control::register(
            zero_cfg.master,
            zero_cfg.ceiling,
            zero_cfg.lookahead_frames,
        );
        let mut zero_proc = Processor::new(zero_cfg).unwrap();
        zero_proc.meter = Some(zero_meter);
        assert!(!zero_proc.use_true_peak);
        assert_eq!(zero_proc.lookahead, 0);
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-sample-peak\""));
        let mut unity = vec![0.5_f32; 64 * 2];
        let expected_unity = unity.clone();
        zero_proc.process(&mut unity).unwrap();
        assert_eq!(unity, expected_unity);
        zero_proc.finish();
        assert_eq!(zero_proc.drain(&mut [0.0_f32; 16]).unwrap(), 0);
    }

    #[test]
    fn neutral_config_rejects_non_finite_samples_while_bypass_preserves_bits() {
        let neutral_cfg = Config {
            channels: 2,
            bypass: 0,
            limiter: 0,
            ..Config::default()
        };
        assert!(neutral_cfg.neutral());
        let mut neutral = Processor::new(neutral_cfg).unwrap();
        let mut bad = [f32::NAN, 0.5, f32::INFINITY, -0.5];
        let bad_bits = bad.map(f32::to_bits);
        assert_eq!(
            neutral.process(&mut bad),
            Err("Invalid output sample".into())
        );
        assert_eq!(bad.map(f32::to_bits), bad_bits);
        assert_eq!(neutral.frame, 0);
        assert!(!neutral.has_input);

        let mut neg_inf = [0.25, f32::NEG_INFINITY];
        assert_eq!(
            neutral.process(&mut neg_inf),
            Err("Invalid output sample".into())
        );

        let mut valid = [0.25_f32, -0.5, 0.75, -0.25];
        let valid_bits = valid.map(f32::to_bits);
        neutral.process(&mut valid).unwrap();
        assert_eq!(valid.map(f32::to_bits), valid_bits);
        assert_eq!(neutral.frame, 2);
        assert!(neutral.has_input);

        let mut bypass = Processor::new(Config {
            channels: 2,
            bypass: 1,
            limiter: 0,
            ..Config::default()
        })
        .unwrap();
        let mut raw = [f32::NAN, 0.5, f32::INFINITY, -0.5];
        let raw_bits = raw.map(f32::to_bits);
        bypass.process(&mut raw).unwrap();
        assert_eq!(raw.map(f32::to_bits), raw_bits);
    }

    #[test]
    fn finite_window_lookahead_eliminates_single_sample_gain_steps() {
        for lookahead in [48_u32, 96, 144] {
            let ceiling = 1.0;
            let cfg = Config {
                channels: 2,
                master: 1.0,
                limiter: 1,
                ceiling,
                lookahead_frames: lookahead,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let total = 1024usize;
            let impulse_frame = 400usize;
            let probe = 0.1_f32;
            let impulse_amp = 10f64.powf(6.0 / 20.0) as f32; // +6 dBFS
            let mut pcm = vec![probe; total * 2];
            pcm[impulse_frame * 2] = impulse_amp;
            pcm[impulse_frame * 2 + 1] = impulse_amp;
            p.process(&mut pcm).unwrap();

            // Output never exceeds ceiling.
            assert!(
                pcm.iter().all(|x| x.is_finite() && x.abs() <= 1.000001),
                "lookahead={lookahead}: output exceeded ceiling"
            );

            // Reconstruct the applied gain around the attack ramp up to the impulse exit frame.
            let exit = impulse_frame + lookahead as usize;
            let mut prev_gain = 1.0_f64;
            let mut worst_step_db = 0.0_f64;
            for f in (impulse_frame + 1)..=exit {
                let input = if f == exit { impulse_amp } else { probe } as f64;
                let gain = (pcm[f * 2] as f64) / input;
                if gain > 0.0 && prev_gain > 0.0 {
                    let step_db = 20.0 * (gain / prev_gain).log10();
                    if step_db < worst_step_db {
                        worst_step_db = step_db;
                    }
                }
                prev_gain = gain;
            }
            // Finite-window linear ramp over W = (lookahead - 6) + 1 frames produces
            // smooth per-sample steps (~-0.20 dB at 48, ~-0.095 dB at 96, ~-0.062 dB at 144)
            // instead of the previous -2.72 dB / -1.10 dB / -0.42 dB single-sample clamp snaps.
            let l_eff = (lookahead - TRUE_PEAK_GROUP_DELAY) as f64;
            let expected_bound_db =
                20.0 * ((0.5_f64) / (0.5_f64 + 0.5_f64 / (l_eff + 1.0))).log10() - 0.05;
            assert!(
                worst_step_db >= expected_bound_db,
                "lookahead={lookahead}: worst single-sample gain step {worst_step_db:.4} dB exceeded smooth bound {expected_bound_db:.4} dB"
            );
        }
    }

    #[test]
    fn true_peak_4x_limits_intersample_12khz_sine_to_ceiling() {
        let ceiling = 1.0;
        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 1,
            ceiling,
            lookahead_frames: 96,
            release_ms: 50.0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        // 12 kHz sine sampled at 45-degree phase at 48 kHz:
        // raw sample peak is 0.955 (< 1.0 ceiling), true peak is 0.955 * sqrt(2) = 1.3506 (+2.61 dBTP).
        let true_amp = 0.955_f64 * std::f64::consts::SQRT_2;
        let frames = 2048usize;
        let mut pcm = Vec::with_capacity(frames * 2);
        for n in 0..frames {
            let s = (true_amp
                * (std::f64::consts::FRAC_PI_2 * n as f64 + std::f64::consts::FRAC_PI_4).sin())
                as f32;
            pcm.push(s);
            pcm.push(s);
        }
        p.process(&mut pcm).unwrap();

        // Measure steady-state 4x true peak on the limited output.
        let mut hist = [0.0_f64; TRUE_PEAK_TAPS_PER_PHASE];
        let mut out_true_peak = 0.0_f64;
        let mut out_sample_peak = 0.0_f64;
        for f in 0..frames {
            let s = pcm[f * 2] as f64;
            let tp = true_peak_4x_sample(&mut hist, s);
            if f >= 512 {
                out_sample_peak = out_sample_peak.max(s.abs());
                out_true_peak = out_true_peak.max(tp);
            }
        }
        // Raw sample peak was 0.955, so true-peak limiting must attenuate it well below 0.955
        // and cap the 4x true peak at <= ceiling.
        assert!(
            out_sample_peak < 0.75,
            "12 kHz +2.61 dBTP sine was not attenuated: sample peak = {out_sample_peak}"
        );
        assert!(
            out_true_peak <= ceiling + 0.005,
            "4x true peak exceeded ceiling: {out_true_peak}"
        );
        assert!(
            out_true_peak >= ceiling - 0.02,
            "4x true peak over-attenuated: {out_true_peak}"
        );
    }

    #[test]
    fn short_lookahead_falls_back_to_sample_peak_and_reports_detector_label() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(0.);

        // Lookahead < 6 frames uses sample-peak fallback and keeps exact lookahead latency.
        for lookahead in [0_u32, 3] {
            let cfg = Config {
                channels: 2,
                master: 1.0,
                limiter: 1,
                ceiling: 0.8,
                lookahead_frames: lookahead,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            assert!(!p.use_true_peak);
            assert!(p.tp_history.is_empty());
            assert!(p.smooth_buf.is_empty());
            let mut pcm = vec![0.2_f32; 64 * 2];
            pcm[20 * 2] = 2.0;
            pcm[20 * 2 + 1] = 2.0;
            p.process(&mut pcm).unwrap();
            assert!(pcm.iter().all(|x| x.is_finite() && x.abs() <= 0.800001));
            p.finish();
            let mut tail = vec![0.0_f32; 32 * 2];
            assert_eq!(p.drain(&mut tail).unwrap(), lookahead as usize);

            let _meter = crate::limiter_control::register(1.0, 0.8, lookahead);
            assert!(
                crate::limiter_control::status().contains("\"detector\":\"linked-sample-peak\"")
            );
        }

        let _meter = crate::limiter_control::register(1.0, 0.8, TRUE_PEAK_GROUP_DELAY);
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));
    }

    #[test]
    fn live_lookahead_crossing_true_peak_threshold_updates_detector_smoothing_tail_and_status() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(0.);

        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 96,
            release_ms: 50.0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let meter = crate::limiter_control::register(cfg.master, cfg.ceiling, cfg.lookahead_frames);
        p.meter = Some(meter);
        let live = p.attach_live_control();

        assert!(p.use_true_peak);
        assert_eq!(p.peak_window, 96 - TRUE_PEAK_GROUP_DELAY);
        assert_eq!(p.smooth_len, (96 - TRUE_PEAK_GROUP_DELAY) as usize + 1);
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));

        let make_12khz_sine = |frames: usize, start_frame: usize| -> Vec<f32> {
            // 12 kHz sine at 45 deg phase: raw peak = 0.764 (< 0.8 ceiling),
            // 4x true peak = 0.764 * sqrt(2) = 1.080 (+2.6 dB above 0.8 ceiling).
            let true_amp = 0.764_f64 * std::f64::consts::SQRT_2;
            let mut buf = Vec::with_capacity(frames * 2);
            for n in 0..frames {
                let idx = (start_frame + n) as f64;
                let s = (true_amp
                    * (std::f64::consts::FRAC_PI_2 * idx + std::f64::consts::FRAC_PI_4).sin())
                    as f32;
                buf.push(s);
                buf.push(s);
            }
            buf
        };

        let mut block = make_12khz_sine(512, 0);
        p.process(&mut block).unwrap();
        assert!(block.iter().all(|x| x.is_finite() && x.abs() <= 0.800001));

        // 1) Cross 6-frame threshold downward: 96 -> 3 (true-peak 4x -> sample-peak).
        let mut next = cfg;
        next.lookahead_frames = 3;
        live.publish(next).unwrap();
        let mut down_block = vec![0.9_f32; 512 * 2];
        p.process(&mut down_block).unwrap();
        assert!(!p.use_true_peak);
        assert_eq!(p.lookahead, 3);
        assert_eq!(p.peak_window, 3);
        assert_eq!(p.smooth_len, 0);
        assert_eq!(p.smooth_pos, 0);
        assert!(down_block.iter().all(|x| x.is_finite()));
        assert!(down_block[300 * 2..].iter().all(|x| x.abs() <= 0.800001));
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-sample-peak\""));

        // 2) Cross exact 6-frame threshold upward: 3 -> 6 (sample-peak -> true-peak 4x, smooth_len = 0).
        next.lookahead_frames = TRUE_PEAK_GROUP_DELAY;
        live.publish(next).unwrap();
        let mut eq6_block = make_12khz_sine(512, 1024);
        p.process(&mut eq6_block).unwrap();
        assert!(p.use_true_peak);
        assert_eq!(p.lookahead, TRUE_PEAK_GROUP_DELAY);
        assert_eq!(p.peak_window, 0);
        assert_eq!(p.smooth_len, 0);
        assert!(eq6_block.iter().all(|x| x.is_finite()));
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));

        // 3) Cross exact 6-frame threshold downward: 6 -> 5 (true-peak 4x -> sample-peak).
        next.lookahead_frames = TRUE_PEAK_GROUP_DELAY - 1;
        live.publish(next).unwrap();
        let mut eq5_block = vec![0.5_f32; 512 * 2];
        p.process(&mut eq5_block).unwrap();
        assert!(!p.use_true_peak);
        assert_eq!(p.lookahead, 5);
        assert_eq!(p.peak_window, 5);
        assert_eq!(p.smooth_len, 0);
        assert!(eq5_block.iter().all(|x| x.is_finite()));
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-sample-peak\""));

        // 4) Stress max lookahead boundary (4800) and back to 48 without out-of-bounds.
        next.lookahead_frames = LIVE_MAX_LOOKAHEAD_FRAMES as u32;
        live.publish(next).unwrap();
        let mut max_block = vec![0.3_f32; 128 * 2];
        p.process(&mut max_block).unwrap();
        assert!(p.use_true_peak);
        assert_eq!(
            p.peak_window,
            LIVE_MAX_LOOKAHEAD_FRAMES as u32 - TRUE_PEAK_GROUP_DELAY
        );
        assert_eq!(
            p.smooth_len,
            LIVE_MAX_LOOKAHEAD_FRAMES - TRUE_PEAK_GROUP_DELAY as usize + 1
        );
        assert!(p.smooth_pos < p.smooth_len);
        assert!(max_block.iter().all(|x| x.is_finite()));
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));

        // 5) Settle at 48 frames (above 6-frame threshold) and verify 4x true-peak limiting + tail length.
        next.lookahead_frames = 48;
        live.publish(next).unwrap();
        let mut up_block = make_12khz_sine(1536, 2048);
        p.process(&mut up_block).unwrap();
        assert!(p.use_true_peak);
        assert_eq!(p.lookahead, 48);
        assert_eq!(p.peak_window, 42);
        assert_eq!(p.smooth_len, 43);
        assert!(p.smooth_pos < p.smooth_len);
        assert!(up_block.iter().all(|x| x.is_finite()));
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-true-peak-4x\""));
        let mut hist = [0.0_f64; TRUE_PEAK_TAPS_PER_PHASE];
        let mut out_true_peak = 0.0_f64;
        for f in 0..1536 {
            let tp = true_peak_4x_sample(&mut hist, up_block[f * 2] as f64);
            if f >= 512 {
                out_true_peak = out_true_peak.max(tp);
            }
        }
        assert!(
            out_true_peak <= 0.8 + 0.005,
            "4x true peak exceeded ceiling after live switch: {out_true_peak}"
        );

        p.finish();
        let mut tail = vec![0.0_f32; 16 * 2];
        let mut drained = 0usize;
        loop {
            let n = p.drain(&mut tail).unwrap();
            if n == 0 {
                break;
            }
            assert!(tail[..n * 2].iter().all(|x| x.is_finite()));
            drained += n;
        }
        assert_eq!(drained, 48);
    }

    #[test]
    fn live_switch_down_below_threshold_drains_exact_delay_plus_lookahead_tail() {
        let _guard = GAIN_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        crate::limiter_control::set_gain(0.);

        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 1,
            ceiling: 0.8,
            lookahead_frames: 96,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let meter = crate::limiter_control::register(cfg.master, cfg.ceiling, cfg.lookahead_frames);
        p.meter = Some(meter);
        let live = p.attach_live_control();

        let mut warmup = vec![0.25_f32; 256 * 2];
        p.process(&mut warmup).unwrap();

        let mut next = cfg;
        next.delay_frames[0] = 10;
        next.delay_frames[1] = 4;
        next.lookahead_frames = 3;
        live.publish(next).unwrap();

        let mut active = vec![0.25_f32; 512 * 2];
        p.process(&mut active).unwrap();
        assert!(!p.use_true_peak);
        assert_eq!(p.max_delay, 10);
        assert_eq!(p.lookahead, 3);
        assert!(crate::limiter_control::status().contains("\"detector\":\"linked-sample-peak\""));

        p.finish();
        let mut tail = vec![0.0_f32; 8 * 2];
        let mut drained = 0usize;
        loop {
            let n = p.drain(&mut tail).unwrap();
            if n == 0 {
                break;
            }
            assert!(tail[..n * 2].iter().all(|x| x.is_finite()));
            drained += n;
        }
        assert_eq!(drained, 13);
    }

    #[test]
    fn live_bypass_exit_with_warm_rings_has_no_silence_or_clicks_for_delay_and_lookahead() {
        for (delay, lookahead) in [(480_u32, 0_u32), (0_u32, 480_u32)] {
            let mut cfg = Config {
                channels: 2,
                bypass: 1,
                master: 1.0,
                limiter: if lookahead > 0 { 1 } else { 0 },
                ceiling: 0.99,
                lookahead_frames: lookahead,
                ..Config::default()
            };
            cfg.delay_frames[0] = delay;
            cfg.delay_frames[1] = delay;

            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            // Warm both live rings while bypassed (bit-exact dry output).
            let mut bypass_block = vec![0.5_f32; 512 * 2];
            let expected_bypass = bypass_block.clone();
            p.process(&mut bypass_block).unwrap();
            assert_eq!(bypass_block, expected_bypass);
            assert_eq!(p.delay_valid_frames, 512);
            assert_eq!(p.pending_valid_frames, 512);
            assert_eq!(p.serial_pending_valid_frames, 512 - u64::from(delay));

            // Exit bypass live and verify continuous 0.5 output with zero silent frames or clicks.
            let mut active_cfg = cfg;
            active_cfg.bypass = 0;
            live.publish(active_cfg).unwrap();

            let mut after_exit = vec![0.5_f32; 1024 * 2];
            p.process(&mut after_exit).unwrap();
            assert!(
                after_exit.iter().all(|&s| (s - 0.5).abs() < 1e-5),
                "delay={delay}, lookahead={lookahead}: dropout or click after warm bypass exit (min={}, max={})",
                after_exit.iter().copied().fold(f32::INFINITY, f32::min),
                after_exit.iter().copied().fold(f32::NEG_INFINITY, f32::max),
            );
            assert_eq!(p.bypass_mix, 0.0);
            assert_eq!(p.lookahead_xfade_left, 0);
        }
    }

    #[test]
    fn live_bypass_exit_before_rings_primed_holds_dry_until_ready() {
        for (delay, lookahead) in [(480_u32, 0_u32), (0_u32, 480_u32)] {
            let mut cfg = Config {
                channels: 2,
                bypass: 1,
                master: 1.0,
                limiter: if lookahead > 0 { 1 } else { 0 },
                ceiling: 0.99,
                lookahead_frames: lookahead,
                ..Config::default()
            };
            cfg.delay_frames[0] = delay;
            cfg.delay_frames[1] = delay;

            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            // Run only 100 frames in bypass (< 480 required for priming).
            let mut short_bypass = vec![0.5_f32; 100 * 2];
            p.process(&mut short_bypass).unwrap();
            assert_eq!(p.delay_valid_frames, 100);
            assert_eq!(p.pending_valid_frames, 100);
            assert_eq!(
                p.serial_pending_valid_frames,
                100u64.saturating_sub(u64::from(delay))
            );

            // Exit bypass early: bypass_mix must stay held at 1.0 until primed, then crossfade cleanly.
            let mut active_cfg = cfg;
            active_cfg.bypass = 0;
            live.publish(active_cfg).unwrap();

            let mut unprimed_block = vec![0.5_f32; 380 * 2];
            p.process(&mut unprimed_block).unwrap();
            assert!(
                unprimed_block.iter().all(|&s| (s - 0.5).abs() < 1e-6),
                "delay={delay}, lookahead={lookahead}: dropout while waiting for priming"
            );
            assert_eq!(
                p.bypass_mix, 1.0,
                "delay={delay}, lookahead={lookahead}: bypass_mix started before rings were primed"
            );

            // Now rings have 480 valid frames: crossfade completes with zero dropouts.
            let mut primed_block = vec![0.5_f32; 512 * 2];
            p.process(&mut primed_block).unwrap();
            assert!(
                primed_block.iter().all(|&s| (s - 0.5).abs() < 1e-5),
                "delay={delay}, lookahead={lookahead}: dropout or click during deferred bypass exit"
            );
            assert_eq!(p.bypass_mix, 0.0);
        }
    }

    #[test]
    fn live_bypass_sanitizes_non_finite_samples_in_warm_rings_while_preserving_dry_bits() {
        let cfg = Config {
            channels: 2,
            bypass: 1,
            master: 1.0,
            limiter: 1,
            ceiling: 0.99,
            lookahead_frames: 4,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut raw = [f32::NAN, f32::INFINITY, f32::NEG_INFINITY, -0.0_f32];
        let raw_bits = raw.map(f32::to_bits);
        p.process(&mut raw).unwrap();
        assert_eq!(raw.map(f32::to_bits), raw_bits);
        assert_eq!(p.delay_valid_frames, 2);
        assert_eq!(p.pending_valid_frames, 2);

        // Exit bypass with finite audio: sanitized warm rings must never leak NaN/Inf.
        let mut active_cfg = cfg;
        active_cfg.bypass = 0;
        live.publish(active_cfg).unwrap();
        let mut finite_block = vec![0.25_f32; 512 * 2];
        p.process(&mut finite_block).unwrap();
        assert!(finite_block.iter().all(|s| s.is_finite()));
    }

    #[test]
    fn live_lookahead_increase_at_100_valid_frames_defers_crossfade_without_silence_or_clicks() {
        let cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 1,
            ceiling: 0.99,
            lookahead_frames: 0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        // Populate 100 valid frames with lookahead = 0.
        let mut warmup = vec![0.5_f32; 100 * 2];
        p.process(&mut warmup).unwrap();
        assert_eq!(p.pending_valid_frames, 100);
        assert!(warmup.iter().all(|&s| (s - 0.5).abs() < 1e-6));

        // Increase lookahead live from 0 to 480 while only 100 frames are valid.
        let mut next = cfg;
        next.lookahead_frames = 480;
        live.publish(next).unwrap();

        // Next 380 frames must hold the previous tap (0.5) and defer lookahead_xfade_left.
        let mut priming = vec![0.5_f32; 380 * 2];
        p.process(&mut priming).unwrap();
        assert!(
            priming.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "silent dropout or click while priming new lookahead tap"
        );
        assert_eq!(p.pending_valid_frames, 480);
        assert_eq!(p.lookahead_xfade_left, XFADE_FRAMES);

        // Once primed, the 256-frame crossfade runs and finishes smoothly with no clicks.
        let mut crossfade = vec![0.5_f32; 512 * 2];
        p.process(&mut crossfade).unwrap();
        assert!(
            crossfade.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "dropout or click during deferred lookahead crossfade"
        );
        assert_eq!(p.lookahead_xfade_left, 0);
    }

    #[test]
    fn live_bypass_exit_with_combined_delay_and_lookahead_has_no_silence_or_jumps() {
        for (delay, lookahead) in [(480_u32, 480_u32), (480_u32, 48_u32)] {
            let mut cfg = Config {
                channels: 2,
                bypass: 1,
                master: 1.0,
                limiter: 1,
                ceiling: 0.99,
                lookahead_frames: lookahead,
                ..Config::default()
            };
            cfg.delay_frames[0] = delay;
            cfg.delay_frames[1] = delay;

            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            // Process 100 frames in bypass (< delay), then exit bypass and process 1,536 frames.
            let mut bypass_block = vec![0.5_f32; 100 * 2];
            p.process(&mut bypass_block).unwrap();
            assert_eq!(p.delay_valid_frames, 100);
            assert_eq!(p.pending_valid_frames, 100);
            assert_eq!(p.serial_pending_valid_frames, 0);

            let mut active_cfg = cfg;
            active_cfg.bypass = 0;
            live.publish(active_cfg).unwrap();

            let mut after_exit = vec![0.5_f32; 1536 * 2];
            p.process(&mut after_exit).unwrap();

            let silent_frames = (0..1536)
                .filter(|&f| after_exit[f * 2].abs() < 1e-6 && after_exit[f * 2 + 1].abs() < 1e-6)
                .count();
            let mut max_jump = 0.0_f32;
            for f in 1..1536 {
                for ch in 0..2 {
                    max_jump =
                        max_jump.max((after_exit[f * 2 + ch] - after_exit[(f - 1) * 2 + ch]).abs());
                }
            }
            assert_eq!(
                silent_frames, 0,
                "delay={delay}, lookahead={lookahead}: unexpected silent frames after bypass exit"
            );
            assert!(
                max_jump < 1e-5,
                "delay={delay}, lookahead={lookahead}: unexpected jump {max_jump} after bypass exit"
            );
            assert!(
                after_exit.iter().all(|&s| (s - 0.5).abs() < 1e-5),
                "delay={delay}, lookahead={lookahead}: unexpected sample excursion (min={}, max={})",
                after_exit.iter().copied().fold(f32::INFINITY, f32::min),
                after_exit.iter().copied().fold(f32::NEG_INFINITY, f32::max),
            );
            assert_eq!(p.bypass_mix, 0.0);
            assert_eq!(p.lookahead_xfade_left, 0);
        }
    }

    #[test]
    fn live_bypass_exit_warms_calibrated_master_and_trim_without_abrupt_jumps() {
        // Case 1: master=0, delay=480, lookahead=48 after 512 bypass frames must smoothly fade
        // from dry 0.5 to mute 0.0 without staying at 0.5 and jumping at frame 528.
        {
            let mut cfg = Config {
                channels: 2,
                bypass: 1,
                master: 0.0,
                limiter: 1,
                ceiling: 0.99,
                lookahead_frames: 48,
                ..Config::default()
            };
            cfg.delay_frames[0] = 480;
            cfg.delay_frames[1] = 480;

            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let mut bypass_block = vec![0.5_f32; 512 * 2];
            let expected_bypass = bypass_block.clone();
            p.process(&mut bypass_block).unwrap();
            assert_eq!(bypass_block, expected_bypass);

            let mut active_cfg = cfg;
            active_cfg.bypass = 0;
            live.publish(active_cfg).unwrap();

            let mut after_exit = vec![0.5_f32; 1536 * 2];
            p.process(&mut after_exit).unwrap();

            let mut max_step = 0.0_f32;
            for f in 1..1536 {
                for ch in 0..2 {
                    max_step =
                        max_step.max((after_exit[f * 2 + ch] - after_exit[(f - 1) * 2 + ch]).abs());
                }
            }
            let expected_step = 0.5_f32 / XFADE_FRAMES as f32;
            assert!(
                max_step <= expected_step + 1e-5,
                "master=0 bypass exit had abrupt jump: max_step={max_step}, expected<={expected_step}"
            );
            assert!(
                after_exit[400 * 2..].iter().all(|&s| s.abs() < 1e-6),
                "master=0 did not settle to mute smoothly"
            );
            assert_eq!(p.bypass_mix, 0.0);
        }

        // Case 2: non-unity master and asymmetric per-channel trim + delay.
        {
            let mut cfg = Config {
                channels: 2,
                bypass: 1,
                master: 0.5,
                limiter: 1,
                ceiling: 0.99,
                lookahead_frames: 48,
                ..Config::default()
            };
            cfg.trim[0] = 1.0;
            cfg.trim[1] = 0.4;
            cfg.delay_frames[0] = 480;
            cfg.delay_frames[1] = 240;

            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let mut bypass_block = vec![0.5_f32; 600 * 2];
            p.process(&mut bypass_block).unwrap();

            let mut active_cfg = cfg;
            active_cfg.bypass = 0;
            live.publish(active_cfg).unwrap();

            let mut after_exit = vec![0.5_f32; 1024 * 2];
            p.process(&mut after_exit).unwrap();

            let mut max_step = 0.0_f32;
            for f in 1..1024 {
                for ch in 0..2 {
                    max_step =
                        max_step.max((after_exit[f * 2 + ch] - after_exit[(f - 1) * 2 + ch]).abs());
                }
            }
            let expected_step = 0.4_f32 / XFADE_FRAMES as f32;
            assert!(
                max_step <= expected_step + 1e-5,
                "calibrated master/trim bypass exit jumped: max_step={max_step}"
            );
            assert!((after_exit[1023 * 2] - 0.25).abs() < 1e-5);
            assert!((after_exit[1023 * 2 + 1] - 0.10).abs() < 1e-5);
            assert_eq!(p.bypass_mix, 0.0);
        }
    }

    #[test]
    fn active_live_delay_increase_defers_crossfade_and_retains_old_tap_with_lookahead() {
        let cfg = Config {
            channels: 2,
            bypass: 0,
            master: 1.0,
            limiter: 1,
            ceiling: 0.99,
            lookahead_frames: 48,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        // Warm 100 active frames with delay = 0 and lookahead = 48.
        let mut warmup = vec![0.5_f32; 100 * 2];
        p.process(&mut warmup).unwrap();
        assert_eq!(p.delay_valid_frames, 100);
        assert_eq!(p.pending_valid_frames, 100);
        assert!(warmup[48 * 2..].iter().all(|&s| (s - 0.5).abs() < 1e-6));

        // Increase both channel delays 0 -> 480 while active.
        let mut next = cfg;
        next.delay_frames[0] = 480;
        next.delay_frames[1] = 480;
        live.publish(next).unwrap();

        // Next 380 frames prime the delay ring while retaining the old valid tap (0.5).
        let mut priming = vec![0.5_f32; 380 * 2];
        p.process(&mut priming).unwrap();
        assert!(
            priming.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "silent dropout or jump while priming active delay increase"
        );
        assert_eq!(p.delay_valid_frames, 480);
        assert_eq!(p.delay_xfade_left, XFADE_FRAMES);

        // Once primed, the 256-frame delay crossfade completes smoothly with zero silent frames.
        let mut settled = vec![0.5_f32; 1024 * 2];
        p.process(&mut settled).unwrap();
        let silent_frames = (0..1024)
            .filter(|&f| settled[f * 2].abs() < 1e-6 && settled[f * 2 + 1].abs() < 1e-6)
            .count();
        assert_eq!(
            silent_frames, 0,
            "silent frames during active delay crossfade"
        );
        assert!(
            settled.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "excursion during active delay crossfade"
        );
        assert_eq!(p.delay_xfade_left, 0);
    }

    #[test]
    fn asymmetric_delay_preserves_per_channel_startup_padding_and_impulses_with_lookahead() {
        for attach_live in [false, true] {
            let mut cfg = Config {
                channels: 2,
                bypass: 0,
                master: 1.0,
                limiter: 1,
                ceiling: 0.99,
                lookahead_frames: 48,
                ..Config::default()
            };
            cfg.delay_frames[0] = 0;
            cfg.delay_frames[1] = 480;

            let mut p = Processor::new(cfg).unwrap();
            let _live = attach_live.then(|| p.attach_live_control());

            let mut pcm = vec![0.0_f32; 1024 * 2];
            pcm[0] = 0.5;
            pcm[1] = 0.5;
            p.process(&mut pcm).unwrap();

            assert!(
                (pcm[48 * 2] - 0.5).abs() < 1e-6,
                "attach_live={attach_live}: left impulse missing at frame 48 (got {})",
                pcm[48 * 2]
            );
            assert!(
                (pcm[528 * 2 + 1] - 0.5).abs() < 1e-6,
                "attach_live={attach_live}: right impulse missing at frame 528 (got {})",
                pcm[528 * 2 + 1]
            );
            for f in 0..1024 {
                let expected_l = if f == 48 { 0.5 } else { 0.0 };
                let expected_r = if f == 528 { 0.5 } else { 0.0 };
                assert!(
                    (pcm[f * 2] - expected_l).abs() < 1e-6,
                    "attach_live={attach_live}: unexpected left sample at frame {f}: {}",
                    pcm[f * 2]
                );
                assert!(
                    (pcm[f * 2 + 1] - expected_r).abs() < 1e-6,
                    "attach_live={attach_live}: unexpected right sample at frame {f}: {}",
                    pcm[f * 2 + 1]
                );
            }
        }
    }

    #[test]
    fn live_bypass_entry_with_simultaneous_delay_increase_preserves_wet_tap_then_reprimes_once_dry()
    {
        let cfg = Config {
            channels: 2,
            bypass: 0,
            master: 1.0,
            limiter: 1,
            ceiling: 0.99,
            lookahead_frames: 48,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        // Warm 1024 active frames at constant stereo 0.5 with delay = 0 and lookahead = 48.
        let mut warmup = vec![0.5_f32; 1024 * 2];
        p.process(&mut warmup).unwrap();
        assert!(warmup[48 * 2..].iter().all(|&s| (s - 0.5).abs() < 1e-6));

        // Publish bypass=1 and both delays 480 together while wet path is audible.
        let mut next = cfg;
        next.bypass = 1;
        next.delay_frames[0] = 480;
        next.delay_frames[1] = 480;
        live.publish(next).unwrap();

        // Bypass-entry crossfade (256 frames) must stay continuously at 0.5 without dropping,
        // then trigger re-priming once bypass_mix reaches 1.0 (dry).
        let mut entry = vec![0.5_f32; XFADE_FRAMES as usize * 2];
        p.process(&mut entry).unwrap();
        assert!(
            entry.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "dropout or dip during bypass entry with delay change (first={}, min={}, max={})",
            entry[0],
            entry.iter().copied().fold(f32::INFINITY, f32::min),
            entry.iter().copied().fold(f32::NEG_INFINITY, f32::max),
        );
        assert_eq!(p.bypass_mix, 1.0);
        assert_eq!(p.serial_pending_valid_frames, 0);
        assert!(!p.reprime_pending_on_dry);

        // Once dry, bypass warming re-primes serial pending history from the new 480-frame delay.
        let mut dry_warm = vec![0.5_f32; 64 * 2];
        p.process(&mut dry_warm).unwrap();
        assert!(dry_warm.iter().all(|&s| s == 0.5));
        assert_eq!(p.serial_pending_valid_frames, 64);

        // Exiting bypass after re-priming stays continuous at 0.5 with zero dropouts.
        let mut exit_cfg = next;
        exit_cfg.bypass = 0;
        live.publish(exit_cfg).unwrap();
        let mut after_exit = vec![0.5_f32; 512 * 2];
        p.process(&mut after_exit).unwrap();
        assert!(
            after_exit.iter().all(|&s| (s - 0.5).abs() < 1e-5),
            "dropout or jump on bypass exit after re-priming"
        );
        assert_eq!(p.bypass_mix, 0.0);
    }

    fn analytical_biquad_mag_db(band: &EqBand, probe_hz: f64, sr: f64) -> f64 {
        let stage = BiquadStage::from_band(band, sr);
        let w = std::f64::consts::TAU * probe_hz / sr;
        let cos_w = w.cos();
        let sin_w = w.sin();
        let cos_2w = (2.0 * w).cos();
        let sin_2w = (2.0 * w).sin();
        let num_re = stage.b0 + stage.b1 * cos_w + stage.b2 * cos_2w;
        let num_im = -(stage.b1 * sin_w + stage.b2 * sin_2w);
        let den_re = 1.0 + stage.a1 * cos_w + stage.a2 * cos_2w;
        let den_im = -(stage.a1 * sin_w + stage.a2 * sin_2w);
        let num_mag = (num_re * num_re + num_im * num_im).sqrt();
        let den_mag = (den_re * den_re + den_im * den_im).sqrt();
        20.0 * (num_mag / den_mag).max(1e-12).log10()
    }

    fn measure_steady_state_gain_db(band: EqBand, probe_hz: f64) -> f64 {
        let mut cfg = Config {
            channels: 1,
            limiter: 0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = band;
        let mut proc = Processor::new(cfg).unwrap();
        let frames = 24000usize;
        let mut pcm: Vec<f32> = (0..frames)
            .map(|i| (0.25 * (std::f64::consts::TAU * probe_hz * i as f64 / 48000.0).sin()) as f32)
            .collect();
        proc.process(&mut pcm).unwrap();
        let tail = &pcm[frames / 2..];
        let rms_out =
            (tail.iter().map(|&s| (s as f64) * (s as f64)).sum::<f64>() / tail.len() as f64).sqrt();
        let rms_in = 0.25 / std::f64::consts::SQRT_2;
        20.0 * (rms_out / rms_in).max(1e-12).log10()
    }

    #[test]
    fn parametric_eq_all_seven_filter_types_match_analytical_response() {
        let cases: &[(&str, EqBand, &[f64])] = &[
            (
                "PK",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_PK,
                    frequency_hz: 1000.0,
                    gain_db: 6.0,
                    q: 2.0,
                },
                &[200.0, 1000.0, 4000.0],
            ),
            (
                "LS",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_LS,
                    frequency_hz: 200.0,
                    gain_db: -6.0,
                    q: 0.707,
                },
                &[40.0, 200.0, 4000.0],
            ),
            (
                "HS",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_HS,
                    frequency_hz: 4000.0,
                    gain_db: 4.5,
                    q: 0.707,
                },
                &[200.0, 4000.0, 12000.0],
            ),
            (
                "LP",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_LP,
                    frequency_hz: 1000.0,
                    gain_db: 0.0,
                    q: 0.707,
                },
                &[200.0, 1000.0, 4000.0],
            ),
            (
                "HP",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_HP,
                    frequency_hz: 1000.0,
                    gain_db: 0.0,
                    q: 0.707,
                },
                &[250.0, 1000.0, 4000.0],
            ),
            (
                "NO",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_NO,
                    frequency_hz: 1000.0,
                    gain_db: 0.0,
                    q: 2.0,
                },
                &[200.0, 800.0, 4000.0],
            ),
            (
                "AP",
                EqBand {
                    enabled: 1,
                    filter_type: EQ_FILTER_AP,
                    frequency_hz: 1000.0,
                    gain_db: 0.0,
                    q: 1.0,
                },
                &[200.0, 1000.0, 4000.0],
            ),
        ];

        for &(name, band, freqs) in cases {
            for &hz in freqs {
                let expected = analytical_biquad_mag_db(&band, hz, 48000.0);
                let measured = measure_steady_state_gain_db(band, hz);
                assert!(
                    (measured - expected).abs() < 0.05,
                    "{name} at {hz} Hz: measured={measured:.4} dB expected={expected:.4} dB"
                );
            }
        }
        // Verify Notch rejects center frequency deeply.
        let notch = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_NO,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 4.0,
        };
        let notch_center = measure_steady_state_gain_db(notch, 1000.0);
        assert!(
            notch_center < -40.0,
            "Notch center attenuation too weak: {notch_center:.2} dB"
        );
    }

    #[test]
    fn parametric_eq_per_channel_preamp_neutral_and_limiter_ceiling() {
        // 1. Neutral EQ config preserves bit-exact passthrough.
        let mut neutral_cfg = Config {
            channels: 2,
            limiter: 0,
            eq_enabled: 1,
            eq_preamp_db: 0.0,
            eq_global_count: 1,
            ..Config::default()
        };
        neutral_cfg.eq_global_bands[0] = EqBand {
            enabled: 0,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 12.0,
            q: 1.0,
        };
        assert!(neutral_cfg.neutral());
        let mut p_neutral = Processor::new(neutral_cfg).unwrap();
        let mut samples = [0.1234567_f32, -0.7654321, 0.0, -0.0];
        let before = samples.map(f32::to_bits);
        p_neutral.process(&mut samples).unwrap();
        assert_eq!(samples.map(f32::to_bits), before);

        // 2. Per-channel isolation: channel 0 gets +6 dB PK at 1 kHz, channel 1 stays flat.
        let mut ch_cfg = Config {
            channels: 2,
            limiter: 0,
            eq_enabled: 1,
            eq_preamp_db: -3.0,
            ..Config::default()
        };
        ch_cfg.eq_channel_counts[0] = 1;
        ch_cfg.eq_channel_bands[0][0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 6.0,
            q: 1.41,
        };
        let mut p_ch = Processor::new(ch_cfg).unwrap();
        let frames = 16000usize;
        let mut stereo = vec![0.0_f32; frames * 2];
        for i in 0..frames {
            let s = (0.2 * (std::f64::consts::TAU * 1000.0 * i as f64 / 48000.0).sin()) as f32;
            stereo[i * 2] = s;
            stereo[i * 2 + 1] = s;
        }
        p_ch.process(&mut stereo).unwrap();
        let tail = &stereo[frames..];
        let rms0 = (tail
            .chunks_exact(2)
            .map(|f| (f[0] as f64).powi(2))
            .sum::<f64>()
            / (tail.len() / 2) as f64)
            .sqrt();
        let rms1 = (tail
            .chunks_exact(2)
            .map(|f| (f[1] as f64).powi(2))
            .sum::<f64>()
            / (tail.len() / 2) as f64)
            .sqrt();
        let rms_in = 0.2 / std::f64::consts::SQRT_2;
        let db0 = 20.0 * (rms0 / rms_in).log10();
        let db1 = 20.0 * (rms1 / rms_in).log10();
        assert!((db0 - 3.0).abs() < 0.05, "ch0 expected +3 dB, got {db0:.4}");
        assert!(
            (db1 - (-3.0)).abs() < 0.05,
            "ch1 expected -3 dB, got {db1:.4}"
        );

        // 3. Extreme +24 dB EQ boost stays finite and strictly within limiter ceiling.
        let mut hot_cfg = Config {
            channels: 2,
            limiter: 1,
            ceiling: 0.9,
            lookahead_frames: 48,
            eq_enabled: 1,
            eq_preamp_db: 12.0,
            eq_global_count: 1,
            ..Config::default()
        };
        hot_cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 24.0,
            q: 1.0,
        };
        let mut p_hot = Processor::new(hot_cfg).unwrap();
        let mut hot_pcm = vec![0.0_f32; 8000 * 2];
        for i in 0..8000 {
            let s = (0.8 * (std::f64::consts::TAU * 1000.0 * i as f64 / 48000.0).sin()) as f32;
            hot_pcm[i * 2] = s;
            hot_pcm[i * 2 + 1] = s;
        }
        p_hot.process(&mut hot_pcm).unwrap();
        assert!(
            hot_pcm.iter().all(|&s| s.is_finite() && s.abs() <= 0.90001),
            "Limiter ceiling violated under +24 dB EQ boost"
        );
    }

    #[test]
    fn parametric_eq_validation_rejects_out_of_range_values() {
        let mut cfg = Config {
            channels: 2,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 1.41,
        };
        assert!(cfg.validate().is_ok());

        for bad_freq in [9.9, 23901.0, f64::NAN, f64::INFINITY] {
            let mut bad = cfg;
            bad.eq_global_bands[0].frequency_hz = bad_freq;
            assert!(bad.validate().is_err());
        }
        for bad_gain in [-24.1, 24.1, f64::NAN] {
            let mut bad = cfg;
            bad.eq_global_bands[0].gain_db = bad_gain;
            assert!(bad.validate().is_err());
        }
        for bad_q in [0.09, 30.1, f64::NAN] {
            let mut bad = cfg;
            bad.eq_global_bands[0].q = bad_q;
            assert!(bad.validate().is_err());
        }
        let mut bad_preamp = cfg;
        bad_preamp.eq_preamp_db = 25.0;
        assert!(bad_preamp.validate().is_err());
        let mut bad_type = cfg;
        bad_type.eq_global_bands[0].filter_type = 7;
        assert!(bad_type.validate().is_err());
    }

    #[test]
    fn live_eq_updates_and_bypass_toggle_are_click_free_and_bounded() {
        let initial = Config {
            channels: 2,
            limiter: 1,
            ceiling: 0.95,
            lookahead_frames: 48,
            eq_enabled: 0,
            ..Config::default()
        };
        let mut p = Processor::new(initial).unwrap();
        let live = p.attach_live_control();

        let make_block = |start_frame: usize, frames: usize| -> Vec<f32> {
            let mut buf = vec![0.0_f32; frames * 2];
            for i in 0..frames {
                let s = (0.3
                    * (std::f64::consts::TAU * 440.0 * (start_frame + i) as f64 / 48000.0).sin())
                    as f32;
                buf[i * 2] = s;
                buf[i * 2 + 1] = s;
            }
            buf
        };

        let mut b0 = make_block(0, 1024);
        p.process(&mut b0).unwrap();

        // Publish live EQ boost + shelf
        let mut eq_on = initial;
        eq_on.eq_enabled = 1;
        eq_on.eq_preamp_db = -2.0;
        eq_on.eq_global_count = 1;
        eq_on.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 440.0,
            gain_db: 6.0,
            q: 1.5,
        };
        live.publish(eq_on).unwrap();

        let mut b1 = make_block(1024, 1024);
        p.process(&mut b1).unwrap();
        assert!(b1.iter().all(|&s| s.is_finite() && s.abs() <= 0.95001));
        let max_step_on = b1
            .chunks_exact(2)
            .collect::<Vec<_>>()
            .windows(2)
            .map(|w| (w[1][0] - w[0][0]).abs())
            .fold(0.0_f32, f32::max);
        assert!(
            max_step_on < 0.08,
            "Click detected on live EQ enable: max_step={max_step_on}"
        );

        // Toggle EQ off live
        let mut eq_off = eq_on;
        eq_off.eq_enabled = 0;
        live.publish(eq_off).unwrap();

        let mut b2 = make_block(2048, 1024);
        p.process(&mut b2).unwrap();
        assert!(b2.iter().all(|&s| s.is_finite() && s.abs() <= 0.95001));
        let max_step_off = b2
            .chunks_exact(2)
            .collect::<Vec<_>>()
            .windows(2)
            .map(|w| (w[1][0] - w[0][0]).abs())
            .fold(0.0_f32, f32::max);
        assert!(
            max_step_off < 0.08,
            "Click detected on live EQ disable: max_step={max_step_off}"
        );
    }

    fn hot_sine_block(
        start_frame: usize,
        frames: usize,
        channels: usize,
        freq_hz: f64,
        amp: f64,
        phase_rad: f64,
    ) -> Vec<f32> {
        let mut out = vec![0.0_f32; frames * channels];
        for f in 0..frames {
            let t = (start_frame + f) as f64 / 48_000.0;
            let s = (amp * (2.0 * std::f64::consts::PI * freq_hz * t + phase_rad).sin()) as f32;
            for ch in 0..channels {
                out[f * channels + ch] = s;
            }
        }
        out
    }

    fn max_abs_d2_ch0(samples: &[f32], channels: usize) -> f64 {
        let frames = samples.len() / channels;
        let mut max_d2 = 0.0_f64;
        for f in 2..frames {
            let x0 = samples[(f - 2) * channels] as f64;
            let x1 = samples[(f - 1) * channels] as f64;
            let x2 = samples[f * channels] as f64;
            max_d2 = max_d2.max((x2 - 2.0 * x1 + x0).abs());
        }
        max_d2
    }

    #[test]
    fn live_limiter_enable_primes_state_and_isolates_crossfade_on_hot_1khz_and_750hz() {
        let amp = 10f64.powf(3.0 / 20.0); // +3 dBFS (~1.412538)
        let ceiling = 0.99_f64;
        let channels = 2_usize;

        // 1 kHz peak phase (phase = pi/2 so frame 0 of transition is a peak) and
        // zero-crossing phase (phase = 0.0 so frame 0 of transition is a zero-crossing).
        for (label, phase_rad) in [
            ("1khz_peak", std::f64::consts::FRAC_PI_2),
            ("1khz_zero", 0.0_f64),
        ] {
            let cfg = Config {
                channels: channels as u32,
                bypass: 0,
                master: 1.0,
                limiter: 0,
                ceiling,
                lookahead_frames: 48,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let warm_frames = 480; // exact 10 cycles of 1 kHz
            let mut warm = hot_sine_block(0, warm_frames, channels, 1000.0, amp, phase_rad);
            p.process(&mut warm).unwrap();
            let pre_last = warm[(warm_frames - 1) * channels] as f64;

            let mut next = cfg;
            next.limiter = 1;
            live.publish(next).unwrap();

            let post_frames = 512;
            let mut post =
                hot_sine_block(warm_frames, post_frames, channels, 1000.0, amp, phase_rad);
            p.process(&mut post).unwrap();

            // Check frame-0 step against natural sine step (~0.185 at zero crossing, ~0.012 at peak).
            let expected_natural_step = (amp
                * (2.0 * std::f64::consts::PI * 1000.0 * warm_frames as f64 / 48_000.0
                    + phase_rad)
                    .sin()
                - pre_last)
                .abs();
            let frame0_step = (post[0] as f64 - pre_last).abs();
            assert!(
                (frame0_step - expected_natural_step).abs() < 0.01,
                "{label}: frame-0 snap too large: step={frame0_step:.6}, natural={expected_natural_step:.6}"
            );

            // Stitch last 2 warmup frames + post frames to measure curvature across boundary.
            let mut stitched = Vec::with_capacity((2 + post_frames) * channels);
            stitched.extend_from_slice(&warm[(warm_frames - 2) * channels..]);
            stitched.extend_from_slice(&post);
            let d2 = max_abs_d2_ch0(&stitched, channels);
            assert!(
                d2 < 0.035,
                "{label}: excessive curvature across limiter enable (max |d2|={d2:.6})"
            );

            // Post-crossfade output must strictly obey ceiling.
            let post_xfade_peak = post[XFADE_FRAMES as usize * channels..]
                .iter()
                .map(|x| (*x as f64).abs())
                .fold(0.0_f64, f64::max);
            assert!(
                post_xfade_peak <= ceiling + 1e-4,
                "{label}: post-crossfade peak {post_xfade_peak:.6} exceeded ceiling {ceiling}"
            );
            assert_eq!(p.lookahead_xfade_left, 0);
        }

        // 750 Hz quadrature sine: period = 64 frames, lookahead = 48 frames (270 deg quadrature).
        {
            let cfg = Config {
                channels: channels as u32,
                bypass: 0,
                master: 1.0,
                limiter: 0,
                ceiling,
                lookahead_frames: 48,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let warm_frames = 512; // exact 8 cycles of 750 Hz
            let mut warm = hot_sine_block(0, warm_frames, channels, 750.0, amp, 0.0);
            p.process(&mut warm).unwrap();

            let mut next = cfg;
            next.limiter = 1;
            live.publish(next).unwrap();

            let post_frames = 512;
            let mut post = hot_sine_block(warm_frames, post_frames, channels, 750.0, amp, 0.0);
            p.process(&mut post).unwrap();

            let mut stitched = Vec::with_capacity((2 + post_frames) * channels);
            stitched.extend_from_slice(&warm[(warm_frames - 2) * channels..]);
            stitched.extend_from_slice(&post);
            let d2 = max_abs_d2_ch0(&stitched, channels);
            assert!(
                d2 < 0.025,
                "750hz_quadrature: excessive curvature across limiter enable (max |d2|={d2:.6})"
            );

            let post_xfade_peak = post[XFADE_FRAMES as usize * channels..]
                .iter()
                .map(|x| (*x as f64).abs())
                .fold(0.0_f64, f64::max);
            assert!(
                post_xfade_peak <= ceiling + 1e-4,
                "750hz_quadrature: post-crossfade peak {post_xfade_peak:.6} exceeded ceiling {ceiling}"
            );
        }

        // Zero-lookahead limiter: 0 -> 1 must still crossfade smoothly over XFADE_FRAMES.
        {
            let cfg = Config {
                channels: channels as u32,
                bypass: 0,
                master: 1.0,
                limiter: 0,
                ceiling,
                lookahead_frames: 0,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let warm_frames = 480;
            let mut warm = hot_sine_block(
                0,
                warm_frames,
                channels,
                1000.0,
                amp,
                std::f64::consts::FRAC_PI_2,
            );
            p.process(&mut warm).unwrap();
            let pre_last = warm[(warm_frames - 1) * channels] as f64;

            let mut next = cfg;
            next.limiter = 1;
            live.publish(next).unwrap();

            let post_frames = 512;
            let mut post = hot_sine_block(
                warm_frames,
                post_frames,
                channels,
                1000.0,
                amp,
                std::f64::consts::FRAC_PI_2,
            );
            p.process(&mut post).unwrap();

            let frame0_step = (post[0] as f64 - pre_last).abs();
            assert!(
                frame0_step < 0.025,
                "lookahead0_enable: frame-0 snap too large: {frame0_step:.6}"
            );
            let post_xfade_peak = post[XFADE_FRAMES as usize * channels..]
                .iter()
                .map(|x| (*x as f64).abs())
                .fold(0.0_f64, f64::max);
            assert!(
                post_xfade_peak <= ceiling + 1e-4,
                "lookahead0_enable: post-crossfade peak {post_xfade_peak:.6} exceeded ceiling {ceiling}"
            );
            assert_eq!(p.lookahead_xfade_left, 0);
        }
    }

    #[test]
    fn live_bypass_exit_and_mid_crossfade_toggle_stay_smooth_and_ceiling_compliant_on_hot_1khz() {
        let amp = 10f64.powf(3.0 / 20.0); // +3 dBFS
        let ceiling = 0.99_f64;
        let channels = 2_usize;

        // Full bypass: 1 -> 0 on +3 dBFS 1 kHz (peak and zero-crossing phases).
        for (label, phase_rad) in [
            ("bypass_exit_peak", std::f64::consts::FRAC_PI_2),
            ("bypass_exit_zero", 0.0_f64),
        ] {
            let cfg = Config {
                channels: channels as u32,
                bypass: 1,
                master: 1.0,
                limiter: 1,
                ceiling,
                lookahead_frames: 48,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let warm_frames = 480;
            let mut warm = hot_sine_block(0, warm_frames, channels, 1000.0, amp, phase_rad);
            let expected_dry = warm.clone();
            p.process(&mut warm).unwrap();
            assert_eq!(
                warm, expected_dry,
                "{label}: full bypass must stay bit-exact"
            );
            let pre_last = warm[(warm_frames - 1) * channels] as f64;

            let mut active = cfg;
            active.bypass = 0;
            live.publish(active).unwrap();

            let post_frames = 512;
            let mut post =
                hot_sine_block(warm_frames, post_frames, channels, 1000.0, amp, phase_rad);
            p.process(&mut post).unwrap();

            let expected_natural_step = (amp
                * (2.0 * std::f64::consts::PI * 1000.0 * warm_frames as f64 / 48_000.0
                    + phase_rad)
                    .sin()
                - pre_last)
                .abs();
            let frame0_step = (post[0] as f64 - pre_last).abs();
            assert!(
                (frame0_step - expected_natural_step).abs() < 0.01,
                "{label}: frame-0 snap too large: step={frame0_step:.6}, natural={expected_natural_step:.6}"
            );

            let mut stitched = Vec::with_capacity((2 + post_frames) * channels);
            stitched.extend_from_slice(&warm[(warm_frames - 2) * channels..]);
            stitched.extend_from_slice(&post);
            let d2 = max_abs_d2_ch0(&stitched, channels);
            assert!(
                d2 < 0.035,
                "{label}: excessive curvature across full bypass exit (max |d2|={d2:.6})"
            );

            let post_xfade_peak = post[XFADE_FRAMES as usize * channels..]
                .iter()
                .map(|x| (*x as f64).abs())
                .fold(0.0_f64, f64::max);
            assert!(
                post_xfade_peak <= ceiling + 1e-4,
                "{label}: post-crossfade peak {post_xfade_peak:.6} exceeded ceiling {ceiling}"
            );
            assert_eq!(p.bypass_mix, 0.0);
        }

        // Mid-crossfade bypass: 0 -> 1 -> 0 toggle on +3 dBFS 1 kHz.
        {
            let cfg = Config {
                channels: channels as u32,
                bypass: 0,
                master: 1.0,
                limiter: 1,
                ceiling,
                lookahead_frames: 48,
                release_ms: 50.0,
                ..Config::default()
            };
            let mut p = Processor::new(cfg).unwrap();
            let live = p.attach_live_control();

            let warm_frames = 480;
            let mut warm = hot_sine_block(
                0,
                warm_frames,
                channels,
                1000.0,
                amp,
                std::f64::consts::FRAC_PI_2,
            );
            p.process(&mut warm).unwrap();

            // Enter bypass for half of XFADE_FRAMES (128 frames), then toggle back to active.
            let mut bypassed = cfg;
            bypassed.bypass = 1;
            live.publish(bypassed).unwrap();

            let half_xfade = (XFADE_FRAMES / 2) as usize;
            let mut mid = hot_sine_block(
                warm_frames,
                half_xfade,
                channels,
                1000.0,
                amp,
                std::f64::consts::FRAC_PI_2,
            );
            p.process(&mut mid).unwrap();
            assert!(
                p.bypass_mix > 0.0 && p.bypass_mix < 1.0,
                "expected mid-crossfade bypass_mix, got {}",
                p.bypass_mix
            );

            live.publish(cfg).unwrap();
            let recover_frames = 512;
            let mut recover = hot_sine_block(
                warm_frames + half_xfade,
                recover_frames,
                channels,
                1000.0,
                amp,
                std::f64::consts::FRAC_PI_2,
            );
            p.process(&mut recover).unwrap();

            let mut stitched = Vec::with_capacity((2 + half_xfade + recover_frames) * channels);
            stitched.extend_from_slice(&warm[(warm_frames - 2) * channels..]);
            stitched.extend_from_slice(&mid);
            stitched.extend_from_slice(&recover);
            let d2 = max_abs_d2_ch0(&stitched, channels);
            assert!(
                d2 < 0.035,
                "mid_crossfade_bypass_toggle: excessive curvature (max |d2|={d2:.6})"
            );

            let settled_peak = recover[XFADE_FRAMES as usize * channels..]
                .iter()
                .map(|x| (*x as f64).abs())
                .fold(0.0_f64, f64::max);
            assert!(
                settled_peak <= ceiling + 1e-4,
                "mid_crossfade_bypass_toggle: settled peak {settled_peak:.6} exceeded ceiling {ceiling}"
            );
            assert_eq!(p.bypass_mix, 0.0);
            assert_eq!(p.lookahead_xfade_left, 0);
        }
    }

    #[test]
    fn live_lookahead_crossfade_clamps_old_tap_to_ceiling_on_hot_transients() {
        let ceiling = 0.99_f64;
        let max_allowed = ceiling as f32 + 1e-6;
        let transitions = [(0, 48), (48, 96), (48, 240), (48, 480), (48, 0)];
        // +6 dBFS (~2.0) and +12 dBFS (~4.0)
        let amplitudes = [2.0_f32, 4.0_f32];

        for &(from_la, to_la) in &transitions {
            for &amp in &amplitudes {
                // Case A: transient arrives right after the live lookahead switch
                // while the 256-frame lookahead crossfade is active.
                let cfg = Config {
                    channels: 2,
                    bypass: 0,
                    master: 1.0,
                    limiter: 1,
                    ceiling,
                    release_ms: 50.0,
                    lookahead_frames: from_la,
                    ..Config::default()
                };
                let mut p = Processor::new(cfg).unwrap();
                let live = p.attach_live_control();

                // Warm enough frames so pending_valid_frames >= max(from_la, to_la)
                // and la_xfade_active starts immediately upon switch.
                let mut warmup = vec![0.1_f32; 600 * 2];
                p.process(&mut warmup).unwrap();

                let mut next = cfg;
                next.lookahead_frames = to_la;
                live.publish(next).unwrap();

                let mut burst = vec![0.0_f32; 512 * 2];
                for f in 16..272 {
                    burst[f * 2] = amp;
                    burst[f * 2 + 1] = -amp;
                }
                p.process(&mut burst).unwrap();

                let peak_a = burst.iter().copied().fold(0.0_f32, |m, s| {
                    assert!(
                        s.is_finite(),
                        "non-finite sample on {from_la}->{to_la} amp={amp}"
                    );
                    m.max(s.abs())
                });
                assert!(
                    peak_a <= max_allowed,
                    "Case A ceiling overshoot on {from_la}->{to_la} amp={amp}: peak={peak_a} > ceiling={ceiling}"
                );

                // Case B: transient is already in the pending ring before the switch,
                // followed by silence so the new tap sees silence while the old tap outputs the transient.
                let mut p2 = Processor::new(cfg).unwrap();
                let live2 = p2.attach_live_control();

                let mut pre = vec![0.0_f32; 600 * 2];
                for f in 560..584 {
                    pre[f * 2] = amp;
                    pre[f * 2 + 1] = -amp;
                }
                p2.process(&mut pre).unwrap();

                live2.publish(next).unwrap();

                let mut post = vec![0.0_f32; 512 * 2];
                p2.process(&mut post).unwrap();

                let peak_b = post.iter().copied().fold(0.0_f32, |m, s| {
                    assert!(
                        s.is_finite(),
                        "non-finite sample on {from_la}->{to_la} amp={amp}"
                    );
                    m.max(s.abs())
                });
                assert!(
                    peak_b <= max_allowed,
                    "Case B ceiling overshoot on {from_la}->{to_la} amp={amp}: peak={peak_b} > ceiling={ceiling}"
                );
            }
        }
    }

    #[test]
    fn live_lookahead_decrease_with_unprimed_old_tap_stays_within_ceiling() {
        let ceiling = 0.99_f64;
        let max_allowed = ceiling as f32 + 1e-6;
        let cfg = Config {
            channels: 2,
            bypass: 0,
            master: 1.0,
            limiter: 1,
            ceiling,
            release_ms: 50.0,
            lookahead_frames: 480,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        // Only 100 valid frames: new lookahead (48) is primed, old lookahead (480) is not.
        let mut warmup = vec![0.5_f32; 100 * 2];
        p.process(&mut warmup).unwrap();
        assert_eq!(p.pending_valid_frames, 100);

        let mut next = cfg;
        next.lookahead_frames = 48;
        live.publish(next).unwrap();

        let mut burst = vec![4.0_f32; 512 * 2];
        p.process(&mut burst).unwrap();
        let peak = burst.iter().copied().fold(0.0_f32, |m, s| {
            assert!(s.is_finite());
            m.max(s.abs())
        });
        assert!(
            peak <= max_allowed,
            "unprimed old-tap decrease exceeded ceiling: peak={peak} > ceiling={ceiling}"
        );
    }

    #[test]
    fn true_peak_taps_f32_match_f64_and_preserve_symmetry() {
        for p in 0..3 {
            for i in 0..TRUE_PEAK_TAPS_PER_PHASE {
                assert_eq!(TRUE_PEAK_TAPS_F32[p][i], TRUE_PEAK_TAPS[p][i] as f32);
            }
        }
        for i in 0..TRUE_PEAK_TAPS_PER_PHASE / 2 {
            assert_eq!(
                TRUE_PEAK_TAPS_F32[1][i],
                TRUE_PEAK_TAPS_F32[1][TRUE_PEAK_TAPS_PER_PHASE - 1 - i]
            );
        }
        for i in 0..TRUE_PEAK_TAPS_PER_PHASE {
            assert_eq!(
                TRUE_PEAK_TAPS_F32[2][i],
                TRUE_PEAK_TAPS_F32[0][TRUE_PEAK_TAPS_PER_PHASE - 1 - i]
            );
        }
    }

    #[test]
    fn true_peak_4x_soa_matches_f64_reference_across_12_and_32_channels() {
        for channels in [1_usize, 2, 12, 32] {
            let frames = 2048_usize;
            let mut ref_hist = vec![[0.0_f64; TRUE_PEAK_TAPS_PER_PHASE]; channels];
            let mut soa_hist = vec![0.0_f32; channels * TRUE_PEAK_RING_SLOTS];
            let mut write_pos = 0_usize;
            let mut silent_frames = TRUE_PEAK_TAPS_PER_PHASE;
            let mut wide_frames = 0_usize;
            let mut frame = vec![0.0_f32; channels];
            let mut max_abs_diff = 0.0_f64;

            for n in 0..frames {
                for (ch, slot) in frame.iter_mut().enumerate() {
                    // Mix of 12 kHz intersample-peak cosine, mid-band sine, and periodic transients
                    // with different per-channel phases and amplitudes.
                    let phase = ch as f64 * 0.37;
                    let s = if (n + ch * 17) % 256 == 50 {
                        1.45 * if ch % 2 == 0 { 1.0 } else { -1.0 }
                    } else if (300..360).contains(&n) {
                        0.0
                    } else {
                        0.75 * (std::f64::consts::FRAC_PI_2 * n as f64 + phase).cos()
                            + 0.35
                                * (std::f64::consts::TAU * 1730.0 * n as f64 / 48_000.0 + phase)
                                    .sin()
                    };
                    *slot = s as f32;
                }

                let mut ref_peak = 0.0_f64;
                for ch in 0..channels {
                    ref_peak =
                        ref_peak.max(true_peak_4x_sample(&mut ref_hist[ch], frame[ch] as f64));
                }
                let soa_peak = true_peak_4x_frame(
                    &mut soa_hist,
                    &mut write_pos,
                    &mut silent_frames,
                    &mut wide_frames,
                    &frame,
                );
                max_abs_diff = max_abs_diff.max((soa_peak - ref_peak).abs());
            }

            assert!(
                max_abs_diff <= 1e-6,
                "channels={channels}: SoA true-peak max diff {max_abs_diff:.3e} exceeded 1e-6"
            );
        }
    }

    #[test]
    fn true_peak_4x_soa_handles_silence_to_impulse_and_tail_decay_transitions() {
        let channels = 12_usize;
        let mut ref_hist = vec![[0.0_f64; TRUE_PEAK_TAPS_PER_PHASE]; channels];
        let mut soa_hist = vec![0.0_f32; channels * TRUE_PEAK_RING_SLOTS];
        let mut write_pos = 0_usize;
        let mut silent_frames = TRUE_PEAK_TAPS_PER_PHASE;
        let mut wide_frames = 0_usize;
        let mut frame = vec![0.0_f32; channels];
        let mut max_abs_diff = 0.0_f64;

        // 1. Sustained leading silence (fast-path).
        for _ in 0..48 {
            frame.fill(0.0);
            let mut ref_peak = 0.0_f64;
            for hist in &mut ref_hist {
                ref_peak = ref_peak.max(true_peak_4x_sample(hist, 0.0));
            }
            let soa_peak = true_peak_4x_frame(
                &mut soa_hist,
                &mut write_pos,
                &mut silent_frames,
                &mut wide_frames,
                &frame,
            );
            assert_eq!(ref_peak, 0.0);
            assert_eq!(soa_peak, 0.0);
            assert_eq!(silent_frames, TRUE_PEAK_TAPS_PER_PHASE);
            assert_eq!(wide_frames, 0);
        }

        // 2. Single-channel impulse after sustained silence, followed by silence tail and
        //    a second impulse on a different channel after re-entering sustained silence.
        for n in 0..96_usize {
            frame.fill(0.0);
            if n == 0 {
                frame[7] = 1.25;
            } else if n == 40 {
                frame[11] = -1.5;
            }
            let mut ref_peak = 0.0_f64;
            for (hist, &sample) in ref_hist.iter_mut().zip(&frame) {
                ref_peak = ref_peak.max(true_peak_4x_sample(hist, sample as f64));
            }
            let soa_peak = true_peak_4x_frame(
                &mut soa_hist,
                &mut write_pos,
                &mut silent_frames,
                &mut wide_frames,
                &frame,
            );
            max_abs_diff = max_abs_diff.max((soa_peak - ref_peak).abs());

            if n == 0 {
                assert_eq!(silent_frames, 0);
                assert!(
                    soa_peak > 0.0,
                    "first impulse after silence must be detected"
                );
            }
            if n == 12 {
                assert_eq!(silent_frames, TRUE_PEAK_TAPS_PER_PHASE);
                assert_eq!(soa_peak, 0.0);
            }
            if n == 40 {
                assert_eq!(silent_frames, 0);
                assert!(
                    soa_peak > 0.0,
                    "second impulse after silence must be detected"
                );
            }
        }

        assert!(
            max_abs_diff <= 1e-6,
            "silence-to-impulse max diff {max_abs_diff:.3e} exceeded 1e-6"
        );
    }

    #[test]
    fn true_peak_4x_soa_resets_ring_and_silence_state_across_live_config_transitions() {
        let cfg = Config {
            channels: 12,
            bypass: 0,
            master: 1.0,
            limiter: 1,
            ceiling: 0.9,
            lookahead_frames: 48,
            release_ms: 50.0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        // Feed active 12 kHz signal to populate tp_history and advance tp_write_pos.
        let mut active = vec![0.0_f32; 256 * 12];
        for n in 0..256 {
            let s = (1.2 * (std::f64::consts::FRAC_PI_2 * n as f64 + 0.5).cos()) as f32;
            for ch in 0..12 {
                active[n * 12 + ch] = s;
            }
        }
        p.process(&mut active).unwrap();
        assert_eq!(p.tp_silent_frames, 0);

        // Disable limiter (triggers prime_limiter_state_from_pending with limiter_active = false),
        // resetting tp_history, tp_write_pos, and tp_silent_frames.
        let mut off = cfg;
        off.limiter = 0;
        live.publish(off).unwrap();
        let mut quiet = vec![0.0_f32; 64 * 12];
        p.process(&mut quiet).unwrap();
        assert_eq!(p.tp_write_pos, 0);
        assert_eq!(p.tp_silent_frames, TRUE_PEAK_TAPS_PER_PHASE);
        assert_eq!(p.tp_wide_frames, 0);
        assert!(p.tp_history.iter().all(|&s| s == 0.0));

        // Re-enable limiter, let the 256-frame enable crossfade finish on silence, then send
        // a hot impulse; it must be caught cleanly after sustained silence and limited to ceiling.
        live.publish(cfg).unwrap();
        let mut settle = vec![0.0_f32; XFADE_FRAMES as usize * 12];
        p.process(&mut settle).unwrap();
        assert_eq!(p.tp_silent_frames, TRUE_PEAK_TAPS_PER_PHASE);

        let mut impulse = vec![0.0_f32; 128 * 12];
        impulse[10 * 12 + 3] = 2.0;
        p.process(&mut impulse).unwrap();
        let max_out = impulse.iter().copied().fold(0.0_f32, |m, s| m.max(s.abs()));
        assert!(
            max_out <= cfg.ceiling as f32 + 1e-4,
            "impulse after live reset exceeded ceiling: {max_out}"
        );
        assert!(
            max_out > 0.1,
            "impulse after live reset was unexpectedly attenuated to {max_out}"
        );
    }

    #[test]
    fn true_peak_4x_extreme_finite_inputs_avoid_f32_overflow_repro() {
        let cfg = Config {
            channels: 1,
            bypass: 0,
            master: 1.0,
            limiter: 1,
            lookahead_frames: 6,
            ceiling: 0.99,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let mut samples = vec![0.0_f32; 1024];
        let extreme = 0.75 * f32::MAX;
        samples[64] = extreme;
        samples[65] = extreme;

        // Verify frame-by-frame true-peak detection matches the f64 reference across the block.
        let mut ref_hist = [0.0_f64; TRUE_PEAK_TAPS_PER_PHASE];
        let mut soa_hist = vec![0.0_f32; TRUE_PEAK_RING_SLOTS];
        let mut write_pos = 0_usize;
        let mut silent_frames = TRUE_PEAK_TAPS_PER_PHASE;
        let mut wide_frames = 0_usize;
        let mut peak_at_70 = 0.0_f64;
        for (idx, &sample) in samples.iter().enumerate() {
            let ref_peak = true_peak_4x_sample(&mut ref_hist, sample as f64);
            let soa_peak = true_peak_4x_frame(
                &mut soa_hist,
                &mut write_pos,
                &mut silent_frames,
                &mut wide_frames,
                &[sample],
            );
            assert!(
                soa_peak.is_finite(),
                "frame {idx}: true peak overflowed to {soa_peak}"
            );
            assert_eq!(
                soa_peak, ref_peak,
                "frame {idx}: guarded f64 path diverged from reference"
            );
            if idx == 70 {
                peak_at_70 = soa_peak;
            }
        }
        assert!(
            peak_at_70.is_finite() && (peak_at_70 - 3.1854839e38).abs() < 1e33,
            "unexpected finite peak at frame 70: {peak_at_70:e}"
        );
        assert_eq!(wide_frames, 0);

        // Verify full Processor output matches the finite reference (~0.7931608 at output[70]).
        p.process(&mut samples).unwrap();
        assert!(samples.iter().all(|s| s.is_finite()));
        assert!(
            (samples[70] - 0.7931608_f32).abs() < 1e-6,
            "output[70] expected ~0.7931608, got {}",
            samples[70]
        );
        assert!(
            (samples[71] - 0.99_f32).abs() < 1e-6,
            "output[71] expected ~0.99, got {}",
            samples[71]
        );
    }

    #[test]
    fn live_eq_update_during_unfinished_crossfade_coalesces_without_step_jump() {
        let mut cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 0,
            lookahead_frames: 0,
            eq_enabled: 1,
            eq_preamp_db: 0.0,
            ..Config::default()
        };
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut warmup = vec![0.5_f32; 64 * 2];
        p.process(&mut warmup).unwrap();
        assert!(warmup.iter().all(|&s| (s - 0.5).abs() < 1e-6));

        // Change preamp from 0 dB to -24 dB, then reverse back to 0 dB after 64 frames
        // (while the 256-frame crossfade is still in progress).
        cfg.eq_preamp_db = -24.0;
        live.publish(cfg).unwrap();
        let mut part1 = vec![0.5_f32; 64 * 2];
        p.process(&mut part1).unwrap();

        cfg.eq_preamp_db = 0.0;
        live.publish(cfg).unwrap();
        let mut part2 = vec![0.5_f32; 512 * 2];
        p.process(&mut part2).unwrap();

        let mut combined = Vec::with_capacity((64 + 512) * 2);
        combined.extend_from_slice(&part1);
        combined.extend_from_slice(&part2);

        let mut max_step = 0.0_f32;
        for f in 1..(64 + 512) {
            for ch in 0..2 {
                max_step = max_step.max((combined[f * 2 + ch] - combined[(f - 1) * 2 + ch]).abs());
            }
        }
        // Previously jumped from ~0.382887 to ~0.033378 (step ~0.3495) in a single sample.
        // Coalescing bounds single-sample step to <= (0.5 - 0.0315) / 256 (~0.00183).
        assert!(
            max_step < 0.0025,
            "mid-crossfade EQ update produced a discontinuity: max_step={max_step}"
        );
        assert!((part2[511 * 2] - 0.5).abs() < 1e-5, "{}", part2[511 * 2]);
        assert!(
            (part2[511 * 2 + 1] - 0.5).abs() < 1e-5,
            "{}",
            part2[511 * 2 + 1]
        );
        assert!(p.is_settled());
    }

    #[test]
    fn eq_filter_tail_drains_bounded_impulse_response_with_zero_delay_and_lookahead() {
        let mut cfg = Config {
            channels: 2,
            master: 1.0,
            limiter: 0,
            lookahead_frames: 0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 0.707,
        };
        assert_eq!(cfg.eq_tail_frames(), 152);

        let mut p = Processor::new(cfg).unwrap();
        // Last-frame impulse on channel 0.
        let mut input = vec![0.0_f32; 16 * 2];
        input[15 * 2] = 1.0;
        p.process(&mut input).unwrap();
        assert!(
            (input[15 * 2] - 0.003916).abs() < 1e-4,
            "unexpected last-frame LP impulse output: {}",
            input[15 * 2]
        );

        p.finish();
        let mut tail = vec![0.0_f32; 256 * 2];
        let drained = p.drain(&mut tail).unwrap();
        assert_eq!(drained, 152);
        assert_eq!(p.drain(&mut tail).unwrap(), 0);

        let peak_64 = (0..64).fold(0.0_f32, |m, f| m.max(tail[f * 2].abs()));
        assert!(
            (peak_64 - 0.059527).abs() < 1e-4,
            "expected ~0.059527 peak over first 64 tail frames, got {peak_64}"
        );
        // Impulse tail decays well below -100 dB by the end of the 152-frame drain.
        assert!(
            tail[(drained - 1) * 2].abs() < 1e-5,
            "tail did not decay: {}",
            tail[(drained - 1) * 2]
        );

        // Extreme low-frequency high-Q filter is bounded to MAX_EQ_TAIL_FRAMES (4800).
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 20.0,
            gain_db: 0.0,
            q: 30.0,
        };
        assert_eq!(cfg.eq_tail_frames(), MAX_EQ_TAIL_FRAMES);

        // Bypassed config has zero EQ tail.
        cfg.bypass = 1;
        assert_eq!(cfg.eq_tail_frames(), 0);
    }

    #[test]
    fn eq_live_crossfade_to_off_drains_outgoing_bank_tail() {
        let mut cfg = Config {
            channels: 1,
            sample_rate: 48000,
            master: 1.0,
            limiter: 0,
            lookahead_frames: 0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 0.707,
        };

        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut warmup = vec![0.0_f32; 512];
        p.process(&mut warmup).unwrap();

        let mut off_cfg = cfg;
        off_cfg.eq_enabled = 0;
        live.publish(off_cfg).unwrap();

        let mut one_zero = [0.0_f32; 1];
        p.process(&mut one_zero).unwrap();
        let mut impulse = [1.0_f32; 1];
        p.process(&mut impulse).unwrap();

        p.finish();
        let mut tail = vec![0.0_f32; 512];
        let drained = p.drain(&mut tail).unwrap();
        assert_eq!(drained, 152);
        assert_eq!(p.drain(&mut tail).unwrap(), 0);

        let peak_64 = (0..64).fold(0.0_f32, |m, f| m.max(tail[f].abs()));
        assert!(
            (peak_64 - 0.057171836).abs() < 1e-4,
            "expected ~0.057171836 peak over first 64 drained frames, got {peak_64}"
        );
        assert!(
            tail[drained - 1].abs() < 1e-5,
            "crossfade tail did not decay: {}",
            tail[drained - 1]
        );
    }

    #[test]
    fn true_peak_4x_preserves_finite_f64_path_across_entire_delayed_history_window() {
        // Test delayed history across all separations (1..=11 frames), including both
        // trailing silence and trailing ordinary-magnitude samples, plus extreme alternating
        // signs that would overflow f32 accumulators (> f32::MAX) or produce inf - inf = NaN.
        let channels = 4_usize;
        let mut ref_hist = vec![[0.0_f64; TRUE_PEAK_TAPS_PER_PHASE]; channels];
        let mut soa_hist = vec![0.0_f32; channels * TRUE_PEAK_RING_SLOTS];
        let mut write_pos = 0_usize;
        let mut silent_frames = TRUE_PEAK_TAPS_PER_PHASE;
        let mut wide_frames = 0_usize;
        let mut frame = vec![0.0_f32; channels];

        let total_frames = 128_usize;
        for n in 0..total_frames {
            frame.fill(0.0);
            // Channel 0: two 0.75 * f32::MAX samples separated by 11 frames (window[0] & window[11]).
            if n == 5 || n == 16 {
                frame[0] = 0.75 * f32::MAX;
            } else if (6..=15).contains(&n) {
                // Ordinary-magnitude non-silent samples between the two extreme frames.
                frame[0] = 0.25;
            }
            // Channel 1: full 12-frame burst of 0.9 * f32::MAX (f64 peak exceeds f32::MAX).
            if (40..52).contains(&n) {
                frame[1] = if n % 2 == 0 {
                    0.9 * f32::MAX
                } else {
                    -0.9 * f32::MAX
                };
            }
            // Channel 2: 0.75 * f32::MAX at k=4 and k=5 pairs (opposite tap signs -> inf - inf = NaN in f32).
            if (70..=73).contains(&n) {
                frame[2] = 0.75 * f32::MAX;
            }
            // Channel 3: ordinary signal after all extremes have aged out (frames >= 90).
            if n >= 90 {
                frame[3] = 0.5 * (n as f32 * 0.3).sin();
            }

            let mut ref_peak = 0.0_f64;
            for ch in 0..channels {
                ref_peak = ref_peak.max(true_peak_4x_sample(&mut ref_hist[ch], frame[ch] as f64));
            }
            let soa_peak = true_peak_4x_frame(
                &mut soa_hist,
                &mut write_pos,
                &mut silent_frames,
                &mut wide_frames,
                &frame,
            );

            assert!(
                soa_peak.is_finite(),
                "frame {n}: true peak overflowed to {soa_peak} (ref={ref_peak:e})"
            );
            if n < 85 {
                // Whenever any extreme sample is inside the 12-frame history window,
                // the guarded f64 path must match the reference exactly.
                if wide_frames > 0 {
                    assert_eq!(
                        soa_peak, ref_peak,
                        "frame {n}: guarded f64 path diverged from reference"
                    );
                }
            } else {
                // Once all extreme samples have exited the 12-frame window, wide_frames returns to 0
                // and ordinary inputs resume the f32 fast path within 1e-6.
                assert_eq!(
                    wide_frames, 0,
                    "frame {n}: wide_frames should be 0 after extreme history aged out"
                );
                assert!(
                    (soa_peak - ref_peak).abs() <= 1e-6,
                    "frame {n}: f32 fast path diff {} exceeded 1e-6",
                    (soa_peak - ref_peak).abs()
                );
            }
        }
    }

    #[test]
    fn eq_queued_off_during_live_crossfade_drains_contributing_banks_bounded() {
        let mut cfg = Config {
            channels: 1,
            sample_rate: 48000,
            master: 1.0,
            limiter: 0,
            lookahead_frames: 0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 0.707,
        };

        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();

        let mut warmup = vec![0.0_f32; 512];
        p.process(&mut warmup).unwrap();

        let mut lp2k = cfg;
        lp2k.eq_global_bands[0].frequency_hz = 2000.0;
        live.publish(lp2k).unwrap();
        let mut mid = vec![0.0_f32; 64];
        p.process(&mut mid).unwrap();

        let mut off_cfg = lp2k;
        off_cfg.eq_enabled = 0;
        live.publish(off_cfg).unwrap();

        let mut one_zero = [0.0_f32; 1];
        p.process(&mut one_zero).unwrap();
        let mut impulse = [1.0_f32; 1];
        p.process(&mut impulse).unwrap();

        p.finish();
        let mut tail = vec![0.0_f32; 512];
        let drained = p.drain(&mut tail).unwrap();
        assert_eq!(drained, 152);
        assert_eq!(p.drain(&mut tail).unwrap(), 0);

        let peak_64 = (0..64).fold(0.0_f32, |m, f| m.max(tail[f].abs()));
        assert!(
            (peak_64 - 0.07096669).abs() < 1e-4,
            "expected ~0.07096669 peak over first 64 drained frames, got {peak_64}"
        );
        assert!(
            tail[drained - 1].abs() < 1e-5,
            "queued crossfade tail did not decay: {}",
            tail[drained - 1]
        );

        // Verify transition drain remains bounded by MAX_EQ_TAIL_FRAMES for long-tail filters.
        let mut long_cfg = cfg;
        long_cfg.eq_global_bands[0].frequency_hz = 20.0;
        long_cfg.eq_global_bands[0].q = 30.0;
        let mut p_long = Processor::new(long_cfg).unwrap();
        let live_long = p_long.attach_live_control();
        let mut w = vec![0.0_f32; 16];
        p_long.process(&mut w).unwrap();
        let mut long_off = long_cfg;
        long_off.eq_enabled = 0;
        live_long.publish(long_off).unwrap();
        let mut imp = [0.0_f32, 1.0_f32];
        p_long.process(&mut imp).unwrap();
        p_long.finish();
        let mut drain_buf = vec![0.0_f32; MAX_EQ_TAIL_FRAMES as usize + 64];
        let long_drained = p_long.drain(&mut drain_buf).unwrap();
        assert!(long_drained > 0 && long_drained <= MAX_EQ_TAIL_FRAMES as usize);
        assert_eq!(long_drained, (XFADE_FRAMES - 2 - 1) as usize);
    }

    #[test]
    fn ffi_boundary_rejects_legacy_v1_440_byte_config_before_copy() {
        #[repr(C)]
        struct LegacyConfigV1 {
            size: u32,
            version: u32,
            channels: u32,
            sample_rate: u32,
            bypass: u32,
            limiter: u32,
            lookahead_frames: u32,
            reserved: u32,
            master: f64,
            ceiling: f64,
            release_ms: f64,
            trim: [f64; 32],
            delay_frames: [u32; 32],
        }
        assert_eq!(std::mem::size_of::<LegacyConfigV1>(), 440);

        let v1 = LegacyConfigV1 {
            size: std::mem::size_of::<LegacyConfigV1>() as u32,
            version: 1,
            channels: 2,
            sample_rate: 48000,
            bypass: 0,
            limiter: 1,
            lookahead_frames: 48,
            reserved: 0,
            master: 1.0,
            ceiling: 0.99,
            release_ms: 50.0,
            trim: [1.0; 32],
            delay_frames: [0; 32],
        };
        let v1_ptr = (&v1 as *const LegacyConfigV1).cast::<Config>();
        assert!(unsafe { read_config_checked(v1_ptr) }.is_err());
        assert!(unsafe { nsp_output_dsp_create(v1_ptr) }.is_null());

        // Even an 8-byte header with v1 size/version or mismatched size must be rejected safely.
        let tiny_v1_header: [u32; 2] = [440, 1];
        let tiny_ptr = tiny_v1_header.as_ptr().cast::<Config>();
        assert!(unsafe { read_config_checked(tiny_ptr) }.is_err());
        assert!(unsafe { nsp_output_dsp_create(tiny_ptr) }.is_null());

        let wrong_size_v2_header: [u32; 2] = [440, CONFIG_ABI_VERSION];
        let wrong_size_ptr = wrong_size_v2_header.as_ptr().cast::<Config>();
        assert!(unsafe { read_config_checked(wrong_size_ptr) }.is_err());
        assert!(unsafe { nsp_output_dsp_create(wrong_size_ptr) }.is_null());

        let wrong_ver_header: [u32; 2] = [std::mem::size_of::<Config>() as u32, 1];
        let wrong_ver_ptr = wrong_ver_header.as_ptr().cast::<Config>();
        assert!(unsafe { read_config_checked(wrong_ver_ptr) }.is_err());
        assert!(unsafe { nsp_output_dsp_create(wrong_ver_ptr) }.is_null());

        assert!(unsafe { read_config_checked(std::ptr::null()) }.is_err());

        // Valid v2 Config is accepted and constructs a working processor.
        let valid = Config::default();
        assert!(unsafe { read_config_checked(&valid) }.is_ok());
        let handle = unsafe { nsp_output_dsp_create(&valid) };
        assert!(!handle.is_null());
        unsafe { nsp_output_dsp_destroy(handle) };
    }

    #[test]
    fn soa_eq_block_matches_scalar_reference_across_12_and_16_channels_and_mixed_counts() {
        for &channels in &[12u32, 16u32] {
            let ch_n = channels as usize;
            let mut cfg = Config {
                channels,
                sample_rate: 48000,
                limiter: 0,
                eq_enabled: 1,
                eq_preamp_db: -2.25,
                eq_global_count: 2,
                ..Config::default()
            };
            cfg.eq_global_bands[0] = EqBand {
                enabled: 1,
                filter_type: EQ_FILTER_PK,
                frequency_hz: 1000.0,
                gain_db: 3.5,
                q: 1.4,
            };
            cfg.eq_global_bands[1] = EqBand {
                enabled: 0, // disabled band should be skipped cleanly
                filter_type: EQ_FILTER_HS,
                frequency_hz: 8000.0,
                gain_db: 6.0,
                q: 0.7,
            };
            for ch in 0..ch_n {
                // Deliberately vary per-channel counts including 0-stage channels when global is 0
                let count = (ch * 3) % 7;
                cfg.eq_channel_counts[ch] = count as u32;
                for (b, band) in cfg.eq_channel_bands[ch].iter_mut().enumerate().take(count) {
                    *band = EqBand {
                        enabled: 1,
                        filter_type: ((ch + b) as u32) % 7,
                        frequency_hz: 120.0 * 1.45_f64.powi(b as i32),
                        gain_db: if (ch + b) % 2 == 0 { 2.0 } else { -2.5 },
                        q: 0.9 + 0.3 * b as f64,
                    };
                }
            }

            let frames = 480usize;
            let mut seed = 0x55aa_1234_9876_fedcu64 ^ channels as u64;
            let mut input = vec![0.0_f64; frames * ch_n];
            for (i, sample) in input.iter_mut().enumerate() {
                if i >= 400 * ch_n {
                    // Drive decay toward the 1e-30 denormal flush threshold
                    *sample = 0.0;
                } else {
                    seed = seed
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add(1442695040888963407);
                    let u = ((seed >> 33) as f64) / ((1u64 << 31) as f64) * 2.0 - 1.0;
                    *sample = 0.4 * u;
                }
            }

            let mut block_bank = EqBank::new_empty(ch_n);
            block_bank.configure_from(&cfg);
            let mut scalar_bank = EqBank::new_empty(ch_n);
            scalar_bank.configure_from(&cfg);

            let mut block_out = input.clone();
            block_bank.process_block(&mut block_out, frames);

            let mut scalar_out = input.clone();
            for frame in scalar_out.chunks_exact_mut(ch_n) {
                for (ch, sample) in frame.iter_mut().enumerate() {
                    *sample = scalar_bank.process_sample(ch, *sample);
                }
            }

            for (idx, (&a, &b)) in block_out.iter().zip(scalar_out.iter()).enumerate() {
                assert_eq!(
                    a.to_bits(),
                    b.to_bits(),
                    "EqBank block vs scalar mismatch at ch={channels} idx={idx}: {a} vs {b}"
                );
            }

            // Also verify mixed-count config with 0 global bands (some channels have 0 total stages)
            let mut mixed_cfg = cfg;
            mixed_cfg.eq_global_count = 0;
            mixed_cfg.eq_preamp_db = 0.0;
            mixed_cfg.limiter = 1;
            mixed_cfg.lookahead_frames = 48;
            for ch in 0..ch_n {
                mixed_cfg.delay_frames[ch] = ((ch * 5) % 23) as u32;
                mixed_cfg.trim[ch] = 0.85 + 0.02 * ch as f64;
            }
            let f32_input: Vec<f32> = input.iter().map(|&x| x as f32).collect();
            let mut p_block = Processor::new(mixed_cfg).unwrap();
            let mut p_single = Processor::new(mixed_cfg).unwrap();

            let mut out_block = f32_input.clone();
            p_block.process(&mut out_block).unwrap();

            let mut out_single = f32_input.clone();
            for frame in out_single.chunks_exact_mut(ch_n) {
                p_single.process(frame).unwrap();
            }

            for (idx, (&a, &b)) in out_block.iter().zip(out_single.iter()).enumerate() {
                assert_eq!(
                    a.to_bits(),
                    b.to_bits(),
                    "Processor tiled vs single-frame mismatch at ch={channels} idx={idx}: {a} vs {b}"
                );
            }
        }
    }

    #[test]
    fn soa_eq_crossfade_and_queued_update_match_scalar_path() {
        let channels = 12usize;
        let mut cfg0 = Config {
            channels: channels as u32,
            sample_rate: 48000,
            limiter: 1,
            lookahead_frames: 48,
            eq_enabled: 1,
            eq_global_count: 2,
            ..Config::default()
        };
        cfg0.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 500.0,
            gain_db: 3.0,
            q: 1.2,
        };
        cfg0.eq_global_bands[1] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LS,
            frequency_hz: 180.0,
            gain_db: -2.0,
            q: 0.707,
        };

        let mut cfg1 = cfg0;
        cfg1.eq_global_bands[0].gain_db = -4.0;
        cfg1.eq_channel_counts[3] = 2;
        cfg1.eq_channel_bands[3][0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_HS,
            frequency_hz: 6000.0,
            gain_db: 3.0,
            q: 0.8,
        };
        cfg1.eq_channel_bands[3][1] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_NO,
            frequency_hz: 2400.0,
            gain_db: 0.0,
            q: 4.0,
        };

        let mut cfg2 = cfg1;
        cfg2.eq_preamp_db = -1.5;
        cfg2.eq_global_bands[1].gain_db = 4.0;

        let mut p_block = Processor::new(cfg0).unwrap();
        let ctrl_block = p_block.attach_live_control();
        let mut p_single = Processor::new(cfg0).unwrap();
        let ctrl_single = p_single.attach_live_control();

        let make_block = |offset: usize, frames: usize| -> Vec<f32> {
            (0..frames * channels)
                .map(|i| {
                    let f = offset + i / channels;
                    let ch = i % channels;
                    (0.35
                        * (std::f64::consts::TAU * (310.0 + 41.0 * ch as f64) * f as f64 / 48000.0)
                            .sin()) as f32
                })
                .collect()
        };

        // Block 0: steady-state EQ (tiled path)
        let mut b0 = make_block(0, 480);
        let mut s0 = b0.clone();
        p_block.process(&mut b0).unwrap();
        for frame in s0.chunks_exact_mut(channels) {
            p_single.process(frame).unwrap();
        }
        assert_eq!(b0, s0);

        // Trigger crossfade to cfg1, then immediately queue cfg2 mid-crossfade
        ctrl_block.publish(cfg1).unwrap();
        ctrl_single.publish(cfg1).unwrap();
        let mut b1 = make_block(480, 100);
        let mut s1 = b1.clone();
        p_block.process(&mut b1).unwrap();
        for frame in s1.chunks_exact_mut(channels) {
            p_single.process(frame).unwrap();
        }
        assert_eq!(b1, s1);

        // Queue cfg2 while xfade_left > 0 (sets has_pending = true)
        ctrl_block.publish(cfg2).unwrap();
        ctrl_single.publish(cfg2).unwrap();
        let mut b2 = make_block(580, 480);
        let mut s2 = b2.clone();
        p_block.process(&mut b2).unwrap();
        for frame in s2.chunks_exact_mut(channels) {
            p_single.process(frame).unwrap();
        }
        assert_eq!(b2, s2);

        // Block 3: back in steady-state tiled EQ with cfg2
        let mut b3 = make_block(1060, 480);
        let mut s3 = b3.clone();
        p_block.process(&mut b3).unwrap();
        for frame in s3.chunks_exact_mut(channels) {
            p_single.process(frame).unwrap();
        }
        assert_eq!(b3, s3);
    }

    #[test]
    fn metered_no_limiter_and_ring_wraparound_preserve_exact_output_and_peaks() {
        // 1) limiter == 0 && meter.is_some() must still compute scalar peak for pre_peak/peak_hold
        let channels = 12usize;
        let mut cfg_nolim = Config {
            channels: channels as u32,
            sample_rate: 48000,
            limiter: 0,
            lookahead_frames: 0,
            master: 1.0,
            eq_enabled: 1,
            eq_preamp_db: 0.0,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg_nolim.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 1.0,
        };
        let mut p_meter = Processor::new(cfg_nolim).unwrap();
        let meter = Arc::new(crate::limiter_control::Meter::default());
        p_meter.meter = Some(Arc::clone(&meter));
        let mut block = vec![0.25_f32; 480 * channels];
        for _ in 0..10 {
            block.fill(0.25_f32);
            p_meter.process(&mut block).unwrap();
        }
        let pre = f64::from_bits(meter.pre.load(Relaxed));
        let hold = f64::from_bits(meter.hold.load(Relaxed));
        assert!(
            (pre - 0.25).abs() < 1e-6 && (hold - 0.25).abs() < 1e-6,
            "metered limiter==0 mode must preserve pre_peak and peak_hold: pre={pre} hold={hold}"
        );

        // 2) True-peak (lookahead=48) and sample-peak (lookahead=4) ring wrap-around parity
        for &lookahead in &[48u32, 4u32] {
            let mut cfg = Config {
                channels: 16,
                sample_rate: 48000,
                limiter: 1,
                lookahead_frames: lookahead,
                ceiling: 0.85,
                release_ms: 25.0,
                eq_enabled: 1,
                eq_global_count: 2,
                ..Config::default()
            };
            cfg.eq_global_bands[0] = EqBand {
                enabled: 1,
                filter_type: EQ_FILTER_PK,
                frequency_hz: 800.0,
                gain_db: 2.0,
                q: 1.0,
            };
            cfg.eq_global_bands[1] = EqBand {
                enabled: 1,
                filter_type: EQ_FILTER_HP,
                frequency_hz: 40.0,
                gain_db: 0.0,
                q: 0.707,
            };
            let wrap_ch = 16usize;
            for (ch, delay) in cfg.delay_frames.iter_mut().enumerate().take(wrap_ch) {
                *delay = ((ch * 3) % 19) as u32;
            }
            let mut p_block = Processor::new(cfg).unwrap();
            let mut p_single = Processor::new(cfg).unwrap();

            // Process 12 blocks (5760 frames) to wrap delay, pending, and peaks rings many times
            for blk in 0..12usize {
                let mut b_buf = vec![0.0_f32; 480 * wrap_ch];
                for f in 0..480 {
                    let t = (blk * 480 + f) as f64 / 48000.0;
                    for ch in 0..wrap_ch {
                        b_buf[f * wrap_ch + ch] = (0.65
                            * (std::f64::consts::TAU * (440.0 + 23.0 * ch as f64) * t).sin())
                            as f32;
                    }
                }
                let mut s_buf = b_buf.clone();
                p_block.process(&mut b_buf).unwrap();
                for frame in s_buf.chunks_exact_mut(wrap_ch) {
                    p_single.process(frame).unwrap();
                }
                for (i, (&a, &b)) in b_buf.iter().zip(s_buf.iter()).enumerate() {
                    assert_eq!(
                        a.to_bits(),
                        b.to_bits(),
                        "ring wrap-around mismatch lookahead={lookahead} blk={blk} i={i}: {a} vs {b}"
                    );
                }
            }
        }
    }

    #[test]
    fn prevalidation_rejects_invalid_and_overflow_samples_across_channels_without_mutation() {
        let mut cfg = Config {
            channels: 16,
            sample_rate: 48000,
            limiter: 1,
            lookahead_frames: 48,
            master: 1.0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_PK,
            frequency_hz: 1000.0,
            gain_db: 1.5,
            q: 1.0,
        };
        for (ch, trim) in cfg.trim.iter_mut().enumerate().take(16) {
            *trim = if ch == 11 { 2.0 } else { 0.5 };
        }
        let mut p = Processor::new(cfg).unwrap();

        for (bad_ch, bad_val) in [
            (0usize, f32::NAN),
            (7, f32::INFINITY),
            (15, f32::NEG_INFINITY),
            (11, f32::MAX), // overflows only on channel 11 where trim == 2.0
        ] {
            let mut pcm = vec![0.1_f32; 480 * 16];
            pcm[123 * 16 + bad_ch] = bad_val;
            let before_bits: Vec<u32> = pcm.iter().map(|s| s.to_bits()).collect();
            let err = p.process(&mut pcm).unwrap_err();
            assert_eq!(err, "Invalid output sample");
            let after_bits: Vec<u32> = pcm.iter().map(|s| s.to_bits()).collect();
            assert_eq!(before_bits, after_bits, "PCM mutated on rejected block");
            assert_eq!(p.frame, 0, "frame counter advanced on rejected block");
            assert!(!p.has_input, "has_input mutated on rejected block");
        }
    }

    #[test]
    fn soa_eq_sparse_and_hybrid_dense_sparse_match_scalar_reference() {
        let cases: &[(&str, usize, usize, f64, usize, usize)] = &[
            ("sparse_1ch_no_preamp", 0, 0, 0.0, 0, 1),
            ("sparse_1ch_with_preamp", 0, 5, -1.5, 0, 1),
            ("hybrid_global8_plus_1ch", 8, 3, -1.0, 8, 1),
        ];
        for &(name, global_count, target_ch, preamp_db, expected_dense, expected_sparse) in cases {
            let channels = 16usize;
            let mut cfg = Config {
                channels: channels as u32,
                sample_rate: 48000,
                limiter: 0,
                lookahead_frames: 0,
                master: 1.05,
                eq_enabled: 1,
                eq_preamp_db: preamp_db,
                eq_global_count: global_count as u32,
                ..Config::default()
            };
            for (i, band) in cfg
                .eq_global_bands
                .iter_mut()
                .enumerate()
                .take(global_count)
            {
                *band = EqBand {
                    enabled: 1,
                    filter_type: (i as u32) % 7,
                    frequency_hz: 80.0 * 1.35_f64.powi(i as i32),
                    gain_db: if i % 2 == 0 { 2.5 } else { -2.0 },
                    q: 1.2 + 0.2 * i as f64,
                };
            }
            cfg.eq_channel_counts[target_ch] = MAX_EQ_BANDS as u32;
            for (b, band) in cfg.eq_channel_bands[target_ch].iter_mut().enumerate() {
                *band = EqBand {
                    enabled: 1,
                    filter_type: ((target_ch + b) as u32) % 7,
                    frequency_hz: 100.0 * 1.26_f64.powi(b as i32),
                    gain_db: if b % 2 == 0 { 2.0 } else { -1.8 },
                    q: 1.4 + 0.15 * b as f64,
                };
            }
            for (ch, trim) in cfg.trim.iter_mut().enumerate().take(channels) {
                *trim = 0.9 + 0.01 * ch as f64;
            }

            let mut p = Processor::new(cfg).unwrap();
            assert_eq!(
                p.eq.banks[p.eq.active_bank].dense_stages, expected_dense,
                "{name}: unexpected dense_stages"
            );
            assert_eq!(
                p.eq.banks[p.eq.active_bank].sparse_channel_count, expected_sparse,
                "{name}: unexpected sparse_channel_count"
            );

            let mut ref_bank = EqBank::new_empty(channels);
            ref_bank.configure_from(&cfg);

            let frames = 480usize;
            let mut pcm = vec![0.0_f32; frames * channels];
            for f in 0..frames {
                for ch in 0..channels {
                    let t = f as f64 / 48000.0;
                    pcm[f * channels + ch] = (0.3
                        * (std::f64::consts::TAU * (180.0 + 41.0 * ch as f64) * t).sin())
                        as f32;
                }
            }
            let mut expected = pcm.clone();
            for f in 0..frames {
                for ch in 0..channels {
                    let gain = cfg.master * cfg.trim[ch];
                    let y = ref_bank.process_sample(ch, expected[f * channels + ch] as f64 * gain);
                    expected[f * channels + ch] = if y.is_finite() {
                        y.clamp(-(f32::MAX as f64), f32::MAX as f64) as f32
                    } else {
                        0.0
                    };
                }
            }

            p.process(&mut pcm).unwrap();
            assert!(
                p.eq.banks[p.eq.active_bank].has_history,
                "{name}: process_block must mark active EQ bank as having history"
            );
            for (i, (&actual, &exp)) in pcm.iter().zip(expected.iter()).enumerate() {
                assert_eq!(
                    actual.to_bits(),
                    exp.to_bits(),
                    "{name}: bit mismatch at sample {i}: actual={actual} expected={exp}"
                );
            }
        }
    }

    #[test]
    fn eq_history_aware_tail_bounds_unprimed_pending_and_drains_primed_banks() {
        let mut cfg = Config {
            channels: 1,
            sample_rate: 48000,
            master: 1.0,
            limiter: 0,
            lookahead_frames: 0,
            eq_enabled: 1,
            eq_global_count: 1,
            ..Config::default()
        };
        cfg.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 1000.0,
            gain_db: 0.0,
            q: 0.707,
        };
        let lp1k_tail = cfg.eq_tail_frames() as usize;

        let mut lp2k = cfg;
        lp2k.eq_global_bands[0].frequency_hz = 2000.0;
        let lp2k_tail = lp2k.eq_tail_frames() as usize;

        let mut resonant = lp2k;
        resonant.eq_global_bands[0] = EqBand {
            enabled: 1,
            filter_type: EQ_FILTER_LP,
            frequency_hz: 30.0,
            gain_db: 0.0,
            q: 10.0,
        };
        let resonant_tail = resonant.eq_tail_frames() as usize;
        assert!(resonant_tail > lp1k_tail && resonant_tail <= MAX_EQ_TAIL_FRAMES as usize);

        // 1) Resonant config queued as pending during an in-flight crossfade has processed
        // zero input and must not inflate drain tail.
        let mut p = Processor::new(cfg).unwrap();
        let live = p.attach_live_control();
        let mut warmup = vec![0.0_f32; 64];
        p.process(&mut warmup).unwrap();
        live.publish(lp2k).unwrap();
        let mut mid = vec![0.0_f32; 64];
        p.process(&mut mid).unwrap();
        live.publish(resonant).unwrap();
        let mut one_zero = [0.0_f32; 1];
        p.process(&mut one_zero).unwrap();
        let mut impulse = [1.0_f32; 1];
        p.process(&mut impulse).unwrap();

        p.finish();
        let mut tail = vec![0.0_f32; lp1k_tail + 64];
        let drained = p.drain(&mut tail).unwrap();
        assert_eq!(drained, lp1k_tail);
        assert_eq!(p.drain(&mut tail).unwrap(), 0);
        assert!(
            tail[drained - 1].abs() > 0.0 && tail[drained - 1].abs() < 1e-5,
            "expected final drained sample to be nonzero and decayed, got {}",
            tail[drained - 1]
        );

        // 2) Resonant pending bank promoted at the very end of finish_frame() before
        // processing any input also has no history and must not add silent drain.
        let mut p_boundary = Processor::new(cfg).unwrap();
        let live_boundary = p_boundary.attach_live_control();
        let mut w = vec![0.0_f32; 16];
        p_boundary.process(&mut w).unwrap();
        live_boundary.publish(lp2k).unwrap();
        let mut first_half = vec![0.0_f32; 64];
        p_boundary.process(&mut first_half).unwrap();
        live_boundary.publish(resonant).unwrap();
        let mut rest = vec![0.0_f32; (XFADE_FRAMES - 64) as usize];
        *rest.last_mut().unwrap() = 1.0;
        p_boundary.process(&mut rest).unwrap();

        p_boundary.finish();
        let mut boundary_tail = vec![0.0_f32; lp2k_tail + 64];
        let boundary_drained = p_boundary.drain(&mut boundary_tail).unwrap();
        assert_eq!(boundary_drained, lp2k_tail);
        assert_eq!(p_boundary.drain(&mut boundary_tail).unwrap(), 0);
        assert!(
            boundary_tail[boundary_drained - 1].abs() > 0.0
                && boundary_tail[boundary_drained - 1].abs() < 1e-5,
            "expected final boundary drained sample to be nonzero and decayed, got {}",
            boundary_tail[boundary_drained - 1]
        );

        // 3) Once a promoted resonant bank processes real input, its full tail drains.
        let mut p_primed = Processor::new(cfg).unwrap();
        let live_primed = p_primed.attach_live_control();
        let mut wp = vec![0.0_f32; 16];
        p_primed.process(&mut wp).unwrap();
        live_primed.publish(lp2k).unwrap();
        let mut fh = vec![0.0_f32; 64];
        p_primed.process(&mut fh).unwrap();
        live_primed.publish(resonant).unwrap();
        let mut finish_first = vec![0.0_f32; (XFADE_FRAMES - 64) as usize];
        p_primed.process(&mut finish_first).unwrap();
        let mut excite = [1.0_f32; 1];
        p_primed.process(&mut excite).unwrap();

        p_primed.finish();
        let mut primed_tail = vec![0.0_f32; resonant_tail + 64];
        let primed_drained = p_primed.drain(&mut primed_tail).unwrap();
        assert_eq!(primed_drained, resonant_tail);
        assert_eq!(p_primed.drain(&mut primed_tail).unwrap(), 0);
        assert!(
            primed_tail[primed_drained - 1] != 0.0,
            "expected final drained sample of primed resonant bank to be nonzero"
        );

        // 4) An active resonant bank WITH history while a pending config is queued drains
        // only through its actual nonzero crossfade contribution window.
        let mut p_active_res = Processor::new(cfg).unwrap();
        let live_active_res = p_active_res.attach_live_control();
        let mut wa = vec![0.0_f32; 16];
        p_active_res.process(&mut wa).unwrap();
        live_active_res.publish(resonant).unwrap();
        let mut excite_res = vec![0.0_f32; 64];
        excite_res[0] = 1.0;
        p_active_res.process(&mut excite_res).unwrap();
        live_active_res.publish(lp2k).unwrap();
        let mut one_frame = [0.0_f32; 1];
        p_active_res.process(&mut one_frame).unwrap();

        p_active_res.finish();
        let expected_window = ((XFADE_FRAMES - 64 - 1) + (XFADE_FRAMES - 1)) as usize;
        let mut window_tail = vec![0.0_f32; expected_window + 64];
        let window_drained = p_active_res.drain(&mut window_tail).unwrap();
        assert_eq!(window_drained, expected_window);
        assert_eq!(p_active_res.drain(&mut window_tail).unwrap(), 0);
        assert!(
            window_tail[window_drained - 1].abs() > 0.0,
            "expected final sample of active resonant crossfade window to be nonzero, got {}",
            window_tail[window_drained - 1]
        );
    }
}
impl Default for Config {
    fn default() -> Self {
        Self {
            size: std::mem::size_of::<Self>() as u32,
            version: CONFIG_ABI_VERSION,
            channels: 12,
            sample_rate: 48000,
            bypass: 0,
            limiter: 1,
            lookahead_frames: 48,
            reserved: 0,
            master: 1.,
            ceiling: 0.99,
            release_ms: 50.,
            trim: [1.; 32],
            delay_frames: [0; 32],
            eq_enabled: 0,
            eq_global_count: 0,
            eq_preamp_db: 0.0,
            eq_global_bands: [EqBand::default(); MAX_EQ_BANDS],
            eq_channel_counts: [0; 32],
            eq_channel_bands: [[EqBand::default(); MAX_EQ_BANDS]; 32],
        }
    }
}
impl Config {
    pub fn validate(&self) -> Result<(), String> {
        if self.size as usize != std::mem::size_of::<Self>()
            || self.version != CONFIG_ABI_VERSION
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
            || self.eq_enabled > 1
            || self.eq_global_count as usize > MAX_EQ_BANDS
            || !self.eq_preamp_db.is_finite()
            || !(-24.0..=24.0).contains(&self.eq_preamp_db)
        {
            return Err("Invalid output DSP config".into());
        }
        for band in self
            .eq_global_bands
            .iter()
            .take(self.eq_global_count as usize)
        {
            band.validate()?;
        }
        for ch in 0..self.channels as usize {
            if !self.trim[ch].is_finite()
                || !(0.0..=16.0).contains(&self.trim[ch])
                || self.delay_frames[ch] > 48000
                || self.eq_channel_counts[ch] as usize > MAX_EQ_BANDS
            {
                return Err("Invalid channel DSP config".into());
            }
            for band in self.eq_channel_bands[ch]
                .iter()
                .take(self.eq_channel_counts[ch] as usize)
            {
                band.validate()?;
            }
        }
        Ok(())
    }
    pub fn eq_active(&self) -> bool {
        if self.eq_enabled == 0 {
            return false;
        }
        if self.eq_preamp_db != 0.0 {
            return true;
        }
        if self.eq_global_bands[..(self.eq_global_count as usize).min(MAX_EQ_BANDS)]
            .iter()
            .any(|b| b.enabled != 0)
        {
            return true;
        }
        let channels = (self.channels as usize).min(32);
        for ch in 0..channels {
            let count = (self.eq_channel_counts[ch] as usize).min(MAX_EQ_BANDS);
            if self.eq_channel_bands[ch][..count]
                .iter()
                .any(|b| b.enabled != 0)
            {
                return true;
            }
        }
        false
    }
    fn eq_config_equal(&self, other: &Self) -> bool {
        if self.eq_enabled != other.eq_enabled
            || self.eq_preamp_db.to_bits() != other.eq_preamp_db.to_bits()
            || self.eq_global_count != other.eq_global_count
        {
            return false;
        }
        let gcount = (self.eq_global_count as usize).min(MAX_EQ_BANDS);
        if self.eq_global_bands[..gcount] != other.eq_global_bands[..gcount] {
            return false;
        }
        let channels = (self.channels as usize).min(32);
        for ch in 0..channels {
            if self.eq_channel_counts[ch] != other.eq_channel_counts[ch] {
                return false;
            }
            let ccount = (self.eq_channel_counts[ch] as usize).min(MAX_EQ_BANDS);
            if self.eq_channel_bands[ch][..ccount] != other.eq_channel_bands[ch][..ccount] {
                return false;
            }
        }
        true
    }
    fn eq_bank_tail_frames(&self) -> u32 {
        if self.eq_enabled == 0 {
            return 0;
        }
        let mut global_tail = 0u32;
        let gcount = (self.eq_global_count as usize).min(MAX_EQ_BANDS);
        for band in &self.eq_global_bands[..gcount] {
            global_tail = global_tail
                .saturating_add(band.tail_frames(self.sample_rate))
                .min(MAX_EQ_TAIL_FRAMES);
        }
        let mut max_ch_tail = 0u32;
        let channels = (self.channels as usize).min(32);
        for ch in 0..channels {
            let mut ch_tail = 0u32;
            let ccount = (self.eq_channel_counts[ch] as usize).min(MAX_EQ_BANDS);
            for band in &self.eq_channel_bands[ch][..ccount] {
                ch_tail = ch_tail
                    .saturating_add(band.tail_frames(self.sample_rate))
                    .min(MAX_EQ_TAIL_FRAMES);
            }
            max_ch_tail = max_ch_tail.max(ch_tail);
        }
        global_tail
            .saturating_add(max_ch_tail)
            .min(MAX_EQ_TAIL_FRAMES)
    }
    #[cfg(test)]
    pub fn eq_tail_frames(&self) -> u32 {
        if self.bypass != 0 {
            return 0;
        }
        self.eq_bank_tail_frames()
    }
    pub fn neutral(&self) -> bool {
        self.master == 1.
            && self.limiter == 0
            && !self.eq_active()
            && (0..self.channels as usize).all(|c| self.trim[c] == 1. && self.delay_frames[c] == 0)
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct ConfigHeader {
    size: u32,
    version: u32,
}

/// Validates the fixed 8-byte `(size, version)` ABI header before copying a v2
/// `Config` across a C FFI boundary.
pub(crate) unsafe fn read_config_checked(config: *const Config) -> Result<Config, String> {
    if config.is_null() {
        return Err("Null output DSP config".into());
    }
    let header = unsafe { std::ptr::read_unaligned(config.cast::<ConfigHeader>()) };
    if header.size as usize != std::mem::size_of::<Config>() || header.version != CONFIG_ABI_VERSION
    {
        return Err("Unsupported output DSP config ABI".into());
    }
    Ok(unsafe { std::ptr::read_unaligned(config) })
}

#[derive(Clone, Copy, Default)]
struct BiquadStage {
    b0: f64,
    b1: f64,
    b2: f64,
    a1: f64,
    a2: f64,
}

impl BiquadStage {
    fn from_band(band: &EqBand, sample_rate: f64) -> Self {
        let omega = std::f64::consts::TAU * band.frequency_hz / sample_rate;
        let sin_w = omega.sin();
        let cos_w = omega.cos();
        let alpha = sin_w / (2.0 * band.q);
        let a_lin = 10.0_f64.powf(band.gain_db / 40.0);
        let two_sqrt_a_alpha = 2.0 * a_lin.sqrt() * alpha;

        let (b0, b1, b2, a0, a1, a2) = match band.filter_type {
            EQ_FILTER_PK => (
                1.0 + alpha * a_lin,
                -2.0 * cos_w,
                1.0 - alpha * a_lin,
                1.0 + alpha / a_lin,
                -2.0 * cos_w,
                1.0 - alpha / a_lin,
            ),
            EQ_FILTER_LS => (
                a_lin * ((a_lin + 1.0) - (a_lin - 1.0) * cos_w + two_sqrt_a_alpha),
                2.0 * a_lin * ((a_lin - 1.0) - (a_lin + 1.0) * cos_w),
                a_lin * ((a_lin + 1.0) - (a_lin - 1.0) * cos_w - two_sqrt_a_alpha),
                (a_lin + 1.0) + (a_lin - 1.0) * cos_w + two_sqrt_a_alpha,
                -2.0 * ((a_lin - 1.0) + (a_lin + 1.0) * cos_w),
                (a_lin + 1.0) + (a_lin - 1.0) * cos_w - two_sqrt_a_alpha,
            ),
            EQ_FILTER_HS => (
                a_lin * ((a_lin + 1.0) + (a_lin - 1.0) * cos_w + two_sqrt_a_alpha),
                -2.0 * a_lin * ((a_lin - 1.0) + (a_lin + 1.0) * cos_w),
                a_lin * ((a_lin + 1.0) + (a_lin - 1.0) * cos_w - two_sqrt_a_alpha),
                (a_lin + 1.0) - (a_lin - 1.0) * cos_w + two_sqrt_a_alpha,
                2.0 * ((a_lin - 1.0) - (a_lin + 1.0) * cos_w),
                (a_lin + 1.0) - (a_lin - 1.0) * cos_w - two_sqrt_a_alpha,
            ),
            EQ_FILTER_LP => (
                (1.0 - cos_w) * 0.5,
                1.0 - cos_w,
                (1.0 - cos_w) * 0.5,
                1.0 + alpha,
                -2.0 * cos_w,
                1.0 - alpha,
            ),
            EQ_FILTER_HP => (
                (1.0 + cos_w) * 0.5,
                -(1.0 + cos_w),
                (1.0 + cos_w) * 0.5,
                1.0 + alpha,
                -2.0 * cos_w,
                1.0 - alpha,
            ),
            EQ_FILTER_NO => (
                1.0,
                -2.0 * cos_w,
                1.0,
                1.0 + alpha,
                -2.0 * cos_w,
                1.0 - alpha,
            ),
            EQ_FILTER_AP => (
                1.0 - alpha,
                -2.0 * cos_w,
                1.0 + alpha,
                1.0 + alpha,
                -2.0 * cos_w,
                1.0 - alpha,
            ),
            _ => (1.0, 0.0, 0.0, 1.0, 0.0, 0.0),
        };
        let inv_a0 = 1.0 / a0;
        Self {
            b0: b0 * inv_a0,
            b1: b1 * inv_a0,
            b2: b2 * inv_a0,
            a1: a1 * inv_a0,
            a2: a2 * inv_a0,
        }
    }
}

const EQ_TILE_FRAMES: usize = 64;

struct EqBank {
    active: bool,
    has_history: bool,
    channels: usize,
    dense_stages: usize,
    sparse_channel_count: usize,
    tail_frames: u32,
    preamp_linear: f64,
    stage_counts: [usize; 32],
    sparse_channels: [usize; 32],
    b0: Box<[f64]>,
    b1: Box<[f64]>,
    b2: Box<[f64]>,
    a1: Box<[f64]>,
    a2: Box<[f64]>,
    z1: Box<[f64]>,
    z2: Box<[f64]>,
}

impl EqBank {
    fn new_empty(channels: usize) -> Self {
        let channels = channels.clamp(1, 32);
        let cap = MAX_EQ_STAGES_PER_CHANNEL * channels;
        Self {
            active: false,
            has_history: false,
            channels,
            dense_stages: 0,
            sparse_channel_count: 0,
            tail_frames: 0,
            preamp_linear: 1.0,
            stage_counts: [0; 32],
            sparse_channels: [0; 32],
            b0: vec![1.0; cap].into_boxed_slice(),
            b1: vec![0.0; cap].into_boxed_slice(),
            b2: vec![0.0; cap].into_boxed_slice(),
            a1: vec![0.0; cap].into_boxed_slice(),
            a2: vec![0.0; cap].into_boxed_slice(),
            z1: vec![0.0; cap].into_boxed_slice(),
            z2: vec![0.0; cap].into_boxed_slice(),
        }
    }

    fn configure_from(&mut self, config: &Config) {
        self.active = config.eq_active();
        self.has_history = false;
        if !self.active {
            self.dense_stages = 0;
            self.sparse_channel_count = 0;
            self.tail_frames = 0;
            self.preamp_linear = 1.0;
            self.stage_counts = [0; 32];
            return;
        }
        self.tail_frames = config.eq_bank_tail_frames();
        self.preamp_linear = if config.eq_preamp_db == 0.0 {
            1.0
        } else {
            10.0_f64.powf(config.eq_preamp_db / 20.0)
        };
        let sr = config.sample_rate as f64;
        let channels = (config.channels as usize).min(self.channels);
        let gcount = (config.eq_global_count as usize).min(MAX_EQ_BANDS);
        let mut max_stages = 0usize;
        for ch in 0..channels {
            let mut idx = 0usize;
            for band in config.eq_global_bands[..gcount].iter() {
                if band.enabled != 0 && idx < MAX_EQ_STAGES_PER_CHANNEL {
                    let stage = BiquadStage::from_band(band, sr);
                    let pos = idx * self.channels + ch;
                    self.b0[pos] = stage.b0;
                    self.b1[pos] = stage.b1;
                    self.b2[pos] = stage.b2;
                    self.a1[pos] = stage.a1;
                    self.a2[pos] = stage.a2;
                    self.z1[pos] = 0.0;
                    self.z2[pos] = 0.0;
                    idx += 1;
                }
            }
            let ccount = (config.eq_channel_counts[ch] as usize).min(MAX_EQ_BANDS);
            for band in config.eq_channel_bands[ch][..ccount].iter() {
                if band.enabled != 0 && idx < MAX_EQ_STAGES_PER_CHANNEL {
                    let stage = BiquadStage::from_band(band, sr);
                    let pos = idx * self.channels + ch;
                    self.b0[pos] = stage.b0;
                    self.b1[pos] = stage.b1;
                    self.b2[pos] = stage.b2;
                    self.a1[pos] = stage.a1;
                    self.a2[pos] = stage.a2;
                    self.z1[pos] = 0.0;
                    self.z2[pos] = 0.0;
                    idx += 1;
                }
            }
            self.stage_counts[ch] = idx;
            max_stages = max_stages.max(idx);
        }
        // Only run the vectorized dense stage loop for leading stages where at
        // least half of channels are active (and channels >= 2); trailing sparse
        // stages run on a per-channel scalar path so channels without EQ do zero
        // biquad work.
        let mut dense_stages = 0usize;
        if channels >= 2 {
            for s in 0..max_stages {
                let active_at_stage = self.stage_counts[..channels]
                    .iter()
                    .filter(|&&c| c > s)
                    .count();
                if active_at_stage * 2 >= channels {
                    dense_stages = s + 1;
                } else {
                    break;
                }
            }
        }
        // Pad unused trailing stages within the dense prefix with identity coefficients
        // so the dense stage loop can iterate uniformly across active channels.
        for ch in 0..channels {
            for s in self.stage_counts[ch]..dense_stages {
                let pos = s * self.channels + ch;
                self.b0[pos] = 1.0;
                self.b1[pos] = 0.0;
                self.b2[pos] = 0.0;
                self.a1[pos] = 0.0;
                self.a2[pos] = 0.0;
                self.z1[pos] = 0.0;
                self.z2[pos] = 0.0;
            }
        }
        let mut sparse_count = 0usize;
        for (ch, &count) in self.stage_counts[..channels].iter().enumerate() {
            if count > dense_stages {
                self.sparse_channels[sparse_count] = ch;
                sparse_count += 1;
            }
        }
        self.dense_stages = dense_stages;
        self.sparse_channel_count = sparse_count;
    }

    #[inline]
    fn effective_tail_frames(&self) -> u32 {
        if self.has_history {
            self.tail_frames
        } else {
            0
        }
    }

    #[inline]
    fn process_sample(&mut self, ch: usize, x: f64) -> f64 {
        if !self.active {
            return x;
        }
        self.has_history = true;
        let mut y = x * self.preamp_linear;
        let count = self.stage_counts[ch];
        let stride = self.channels;
        for s in 0..count {
            let pos = s * stride + ch;
            let b0 = self.b0[pos];
            let b1 = self.b1[pos];
            let b2 = self.b2[pos];
            let a1 = self.a1[pos];
            let a2 = self.a2[pos];
            let z1 = self.z1[pos];
            let z2 = self.z2[pos];
            let out = b0 * y + z1;
            let next_z1 = b1 * y - a1 * out + z2;
            let next_z2 = b2 * y - a2 * out;
            self.z1[pos] = if next_z1.abs() < 1e-30 { 0.0 } else { next_z1 };
            self.z2[pos] = if next_z2.abs() < 1e-30 { 0.0 } else { next_z2 };
            y = out;
        }
        y
    }

    #[inline]
    fn process_block(&mut self, buf: &mut [f64], frames: usize) {
        if !self.active || frames == 0 {
            return;
        }
        self.has_history = true;
        let channels = self.channels;
        let total = frames * channels;
        debug_assert!(buf.len() >= total);
        let buf = &mut buf[..total];
        if self.preamp_linear != 1.0 {
            let preamp = self.preamp_linear;
            for s in buf.iter_mut() {
                *s *= preamp;
            }
        }
        for s in 0..self.dense_stages {
            let base = s * channels;
            let b0 = &self.b0[base..base + channels];
            let b1 = &self.b1[base..base + channels];
            let b2 = &self.b2[base..base + channels];
            let a1 = &self.a1[base..base + channels];
            let a2 = &self.a2[base..base + channels];
            let z1 = &mut self.z1[base..base + channels];
            let z2 = &mut self.z2[base..base + channels];

            for frame in buf.chunks_exact_mut(channels) {
                for ch in 0..channels {
                    let x = frame[ch];
                    let y = b0[ch] * x + z1[ch];
                    let next_z1 = b1[ch] * x - a1[ch] * y + z2[ch];
                    let next_z2 = b2[ch] * x - a2[ch] * y;
                    z1[ch] = if next_z1.abs() < 1e-30 { 0.0 } else { next_z1 };
                    z2[ch] = if next_z2.abs() < 1e-30 { 0.0 } else { next_z2 };
                    frame[ch] = y;
                }
            }
        }
        let sparse_channels = self.sparse_channels;
        for &ch in &sparse_channels[..self.sparse_channel_count] {
            let count = self.stage_counts[ch];
            for s in self.dense_stages..count {
                let pos = s * channels + ch;
                let b0 = self.b0[pos];
                let b1 = self.b1[pos];
                let b2 = self.b2[pos];
                let a1 = self.a1[pos];
                let a2 = self.a2[pos];
                let mut z1 = self.z1[pos];
                let mut z2 = self.z2[pos];
                for frame in buf.chunks_exact_mut(channels) {
                    let x = frame[ch];
                    let y = b0 * x + z1;
                    let next_z1 = b1 * x - a1 * y + z2;
                    let next_z2 = b2 * x - a2 * y;
                    z1 = if next_z1.abs() < 1e-30 { 0.0 } else { next_z1 };
                    z2 = if next_z2.abs() < 1e-30 { 0.0 } else { next_z2 };
                    frame[ch] = y;
                }
                self.z1[pos] = z1;
                self.z2[pos] = z2;
            }
        }
    }
}

struct EqState {
    banks: [EqBank; 2],
    active_bank: usize,
    xfade_left: u32,
    pending_config: Config,
    has_pending: bool,
}

impl EqState {
    fn new(config: &Config) -> Box<Self> {
        let channels = config.channels as usize;
        let mut state = Box::new(Self {
            banks: [EqBank::new_empty(channels), EqBank::new_empty(channels)],
            active_bank: 0,
            xfade_left: 0,
            pending_config: *config,
            has_pending: false,
        });
        state.banks[0].configure_from(config);
        state
    }

    fn update(&mut self, config: &Config, crossfade: bool) {
        if !crossfade {
            self.banks[self.active_bank].configure_from(config);
            self.xfade_left = 0;
            self.has_pending = false;
        } else if self.xfade_left > 0 {
            // Coalesce updates arriving during an in-flight crossfade instead of
            // overwriting the outgoing bank while it still contributes to output.
            self.pending_config = *config;
            self.has_pending = true;
        } else {
            let next_bank = 1 - self.active_bank;
            self.banks[next_bank].configure_from(config);
            self.active_bank = next_bank;
            self.xfade_left = XFADE_FRAMES;
            self.has_pending = false;
        }
    }

    #[inline]
    fn needs_processing(&self) -> bool {
        self.xfade_left > 0 || self.has_pending || self.banks[self.active_bank].active
    }

    fn active_tail_frames(&self) -> u32 {
        let active_tail = self.banks[self.active_bank].effective_tail_frames();
        if self.xfade_left == 0 {
            return active_tail.min(MAX_EQ_TAIL_FRAMES);
        }
        let prev_idx = 1 - self.active_bank;
        // Outgoing bank contributes with non-zero weight while xfade_left > 1
        // (on the final crossfade frame xfade_left == 1, eq_xfade_t == 1.0).
        let prev_contrib = self.banks[prev_idx]
            .effective_tail_frames()
            .min(self.xfade_left.saturating_sub(1));
        let active_contrib = if self.has_pending {
            // Active bank contributes through the remainder of the current crossfade
            // and then as the outgoing bank during the queued XFADE_FRAMES crossfade.
            // The queued pending_config has no filter history and receives only zero
            // input during drain, so it contributes no tail of its own.
            let pending_active_window = self
                .xfade_left
                .saturating_add(XFADE_FRAMES.saturating_sub(1));
            active_tail.min(pending_active_window)
        } else {
            active_tail
        };
        active_contrib.max(prev_contrib).min(MAX_EQ_TAIL_FRAMES)
    }

    #[inline]
    fn process_sample(&mut self, ch: usize, x: f64, xfade_t: f64) -> f64 {
        if self.xfade_left > 0 {
            let prev_idx = 1 - self.active_bank;
            let y_prev = self.banks[prev_idx].process_sample(ch, x);
            let y_new = self.banks[self.active_bank].process_sample(ch, x);
            y_prev * (1.0 - xfade_t) + y_new * xfade_t
        } else {
            self.banks[self.active_bank].process_sample(ch, x)
        }
    }

    #[inline]
    fn finish_frame(&mut self) {
        if self.xfade_left > 0 {
            self.xfade_left -= 1;
            if self.xfade_left == 0 && self.has_pending {
                let next_bank = 1 - self.active_bank;
                self.banks[next_bank].configure_from(&self.pending_config);
                self.active_bank = next_bank;
                self.xfade_left = XFADE_FRAMES;
                self.has_pending = false;
            }
        }
    }
}
pub(crate) const TRUE_PEAK_GROUP_DELAY: u32 = 6;
const TRUE_PEAK_TAPS_PER_PHASE: usize = 12;
const TRUE_PEAK_RING_SLOTS: usize = 2 * TRUE_PEAK_TAPS_PER_PHASE;

/// 4-phase, 12-tap/phase (48-tap) 4x oversampling FIR filter for 48 kHz true-peak detection
/// (ITU-R BS.1770-4 Annex 2 compliant 4x polyphase architecture, 6-frame group delay).
/// Phase 0 is the exact integer delay `hist[6]` (`x[t - 6]`); phases 1..=3 interpolate
/// `+1/4`, `+2/4`, and `+3/4` samples with unity DC gain per phase.
const TRUE_PEAK_TAPS: [[f64; TRUE_PEAK_TAPS_PER_PHASE]; 3] = [
    // Phase 1 (+1/4 sample, delay 5.75 frames)
    [
        -0.00315436405778696,
        0.01225534256424593,
        -0.03172678883704089,
        0.06744383150546393,
        -0.13392710172234765,
        0.32736497069832204,
        0.8533435658306957,
        -0.12033073184123082,
        0.03587404124246684,
        -0.00820995667829392,
        -0.00032027281101769,
        0.00138746410652341,
    ],
    // Phase 2 (+2/4 sample, delay 5.50 frames)
    [
        -0.00247669900800650,
        0.01058385986563484,
        -0.03094616893838737,
        0.0751082622912431,
        -0.17635456066684882,
        0.6240853064563647,
        0.6240853064563647,
        -0.17635456066684882,
        0.0751082622912431,
        -0.03094616893838737,
        0.01058385986563484,
        -0.00247669900800650,
    ],
    // Phase 3 (+3/4 sample, delay 5.25 frames)
    [
        0.00138746410652341,
        -0.00032027281101769,
        -0.00820995667829392,
        0.03587404124246684,
        -0.12033073184123082,
        0.8533435658306957,
        0.32736497069832204,
        -0.13392710172234765,
        0.06744383150546393,
        -0.03172678883704089,
        0.01225534256424593,
        -0.00315436405778696,
    ],
];

const TRUE_PEAK_TAPS_F32: [[f32; TRUE_PEAK_TAPS_PER_PHASE]; 3] = {
    let mut out = [[0.0_f32; TRUE_PEAK_TAPS_PER_PHASE]; 3];
    let mut p = 0;
    while p < 3 {
        let mut i = 0;
        while i < TRUE_PEAK_TAPS_PER_PHASE {
            out[p][i] = TRUE_PEAK_TAPS[p][i] as f32;
            i += 1;
        }
        p += 1;
    }
    out
};

/// Upper magnitude threshold for evaluating the 4x polyphase FIR in `f32`.
/// When every sample in the 12-frame history window satisfies `|x| <= f32::MAX * 0.25`,
/// both `(a + b)` (`<= 0.5 * f32::MAX`) and all phase accumulators (`< 0.5 * f32::MAX`)
/// remain strictly finite in `f32`. Larger finite samples activate the guarded `f64` path
/// for the full 12-frame lifetime of the sample in the ring buffer.
const TRUE_PEAK_F32_SAFE_MAX_BITS: u32 = (f32::MAX * 0.25).to_bits();

#[cfg(test)]
#[inline]
fn true_peak_4x_sample(hist: &mut [f64], sample: f64) -> f64 {
    hist.copy_within(0..TRUE_PEAK_TAPS_PER_PHASE - 1, 1);
    hist[0] = sample;
    let mut peak = hist[TRUE_PEAK_GROUP_DELAY as usize].abs();
    for taps in &TRUE_PEAK_TAPS {
        let mut acc = 0.0_f64;
        for (tap, &x) in taps.iter().zip(hist.iter()) {
            acc += tap * x;
        }
        peak = peak.max(acc.abs());
    }
    peak
}

#[cold]
#[inline(never)]
fn true_peak_4x_frame_f64(window: &[f32], channels: usize) -> f64 {
    let p0_row = &window[TRUE_PEAK_GROUP_DELAY as usize * channels
        ..(TRUE_PEAK_GROUP_DELAY as usize + 1) * channels];
    let mut peak = 0.0_f64;
    for ch in 0..channels {
        let mut ch_peak = (p0_row[ch] as f64).abs();
        for taps in &TRUE_PEAK_TAPS {
            let mut acc = 0.0_f64;
            for (i, &tap) in taps.iter().enumerate() {
                acc += tap * (window[i * channels + ch] as f64);
            }
            ch_peak = ch_peak.max(acc.abs());
        }
        peak = peak.max(ch_peak);
    }
    peak
}

/// Evaluates the 4x polyphase true-peak FIR across all channels for one frame using a
/// channel-contiguous Structure-of-Arrays (SoA) doubled ring buffer of `2 * 12` slots
/// (`history[slot * channels + ch]`).
///
/// Exploits Phase 2 symmetry (`t2[i] == t2[11 - i]`) and Phase 1 / Phase 3 mirror symmetry
/// (`t3[i] == t1[11 - i]`) so inner loops vectorize cleanly across channels, skips FIR
/// evaluation during sustained all-channel silence, and falls back to `f64` whenever any
/// sample in the 12-frame history window exceeds `f32::MAX * 0.25`.
#[inline]
fn true_peak_4x_frame(
    history: &mut [f32],
    write_pos: &mut usize,
    silent_frames: &mut usize,
    wide_frames: &mut usize,
    frame: &[f32],
) -> f64 {
    let channels = frame.len();
    if channels == 0 {
        return 0.0;
    }
    debug_assert!(channels <= 32);
    let mut or_abs_bits = 0_u32;
    let mut needs_wide = false;
    for &s in frame {
        let abs_bits = s.to_bits() & 0x7fff_ffff;
        or_abs_bits |= abs_bits;
        needs_wide |= abs_bits > TRUE_PEAK_F32_SAFE_MAX_BITS;
    }
    let is_silent = or_abs_bits == 0;
    if is_silent && *silent_frames >= TRUE_PEAK_TAPS_PER_PHASE {
        *wide_frames = 0;
        return 0.0;
    }

    let pos = if *write_pos == 0 {
        TRUE_PEAK_TAPS_PER_PHASE - 1
    } else {
        *write_pos - 1
    };
    *write_pos = pos;

    let slot_a = pos * channels;
    let slot_b = (pos + TRUE_PEAK_TAPS_PER_PHASE) * channels;
    if is_silent {
        history[slot_a..slot_a + channels].fill(0.0);
        history[slot_b..slot_b + channels].fill(0.0);
        *silent_frames += 1;
        *wide_frames = wide_frames.saturating_sub(1);
        if *silent_frames >= TRUE_PEAK_TAPS_PER_PHASE {
            return 0.0;
        }
    } else {
        history[slot_a..slot_a + channels].copy_from_slice(frame);
        history[slot_b..slot_b + channels].copy_from_slice(frame);
        *silent_frames = 0;
        if needs_wide {
            *wide_frames = TRUE_PEAK_TAPS_PER_PHASE;
        } else {
            *wide_frames = wide_frames.saturating_sub(1);
        }
    }

    let window = &history[slot_a..slot_b];
    if *wide_frames > 0 {
        return true_peak_4x_frame_f64(window, channels);
    }
    let mut p1_buf = [0.0_f32; 32];
    let mut p2_buf = [0.0_f32; 32];
    let mut p3_buf = [0.0_f32; 32];
    let p1 = &mut p1_buf[..channels];
    let p2 = &mut p2_buf[..channels];
    let p3 = &mut p3_buf[..channels];

    let t1 = &TRUE_PEAK_TAPS_F32[0];
    let t2 = &TRUE_PEAK_TAPS_F32[1];
    let half = TRUE_PEAK_TAPS_PER_PHASE / 2;
    for k in 0..half {
        let a_row = &window[k * channels..(k + 1) * channels];
        let b_row = &window[(TRUE_PEAK_TAPS_PER_PHASE - 1 - k) * channels
            ..(TRUE_PEAK_TAPS_PER_PHASE - k) * channels];
        let c1a = t1[k];
        let c1b = t1[TRUE_PEAK_TAPS_PER_PHASE - 1 - k];
        let c2 = t2[k];
        for ch in 0..channels {
            let a = a_row[ch];
            let b = b_row[ch];
            p2[ch] += c2 * (a + b);
            p1[ch] += c1a * a + c1b * b;
            p3[ch] += c1b * a + c1a * b;
        }
    }

    let p0_row = &window[TRUE_PEAK_GROUP_DELAY as usize * channels
        ..(TRUE_PEAK_GROUP_DELAY as usize + 1) * channels];
    let mut peak = 0.0_f32;
    for ch in 0..channels {
        let ch_peak = p0_row[ch]
            .abs()
            .max(p1[ch].abs())
            .max(p2[ch].abs())
            .max(p3[ch].abs());
        peak = peak.max(ch_peak);
    }
    peak as f64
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

#[derive(Clone, Copy)]
struct LiveBufferLimits {
    tp_history_len: usize,
    peaks_len: usize,
    smooth_buf_len: usize,
}

#[derive(Clone, Copy)]
struct DerivedOutputParams {
    max_delay: u32,
    limiter_active: bool,
    lookahead: u32,
    use_true_peak: bool,
    peak_window: u32,
    smooth_len: usize,
    release: f64,
}

impl DerivedOutputParams {
    fn from_config(config: &Config, limits: Option<LiveBufferLimits>) -> Self {
        let channels = config.channels as usize;
        let bypassed = config.bypass != 0;
        let max_delay = if bypassed {
            0
        } else {
            config.delay_frames[..channels]
                .iter()
                .copied()
                .max()
                .unwrap_or(0)
        };
        let limiter_active = config.limiter != 0 && !bypassed;
        let lookahead = if limiter_active {
            config.lookahead_frames
        } else {
            0
        };
        let has_tp_capacity = limits
            .map(|l| l.tp_history_len >= channels * TRUE_PEAK_RING_SLOTS)
            .unwrap_or(true);
        let use_true_peak = limiter_active && lookahead >= TRUE_PEAK_GROUP_DELAY && has_tp_capacity;
        let effective_lookahead = if use_true_peak {
            lookahead - TRUE_PEAK_GROUP_DELAY
        } else {
            0
        };
        let raw_peak_window = if use_true_peak {
            effective_lookahead
        } else {
            lookahead
        };
        let peak_window = match limits {
            Some(l) => raw_peak_window.min(l.peaks_len.saturating_sub(1) as u32),
            None => raw_peak_window,
        };
        let smooth_len = if limiter_active && effective_lookahead > 0 {
            let raw_smooth_len = effective_lookahead as usize + 1;
            match limits {
                Some(l) => raw_smooth_len.min(l.smooth_buf_len),
                None => raw_smooth_len,
            }
        } else {
            0
        };
        let release = if config.release_ms == 0. {
            0.
        } else {
            (-1.0 / (config.release_ms * 0.001 * 48000.)).exp()
        };
        Self {
            max_delay,
            limiter_active,
            lookahead,
            use_true_peak,
            peak_window,
            smooth_len,
            release,
        }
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
    prev_limiter_active: bool,
    lookahead_xfade_left: u32,
    pending_valid_frames: u64,
    serial_pending_valid_frames: u64,
    reprime_pending_on_dry: bool,
    limit_threshold: f64,
    pre_peak: f64,
    post_peak: f64,
    peak_hold: f64,
    max_reduction: f64,
    window_frames: u64,
    limited_frames: u64,
    window_min_envelope: f64,
    config: Config,
    eq: Box<EqState>,
    eq_tile: Box<[f64]>,
    delay: Vec<f32>,
    pending: Vec<f32>,
    peaks: Vec<Peak>,
    tp_history: Vec<f32>,
    tp_write_pos: usize,
    tp_silent_frames: usize,
    tp_wide_frames: usize,
    smooth_buf: Vec<f64>,
    smooth_len: usize,
    smooth_pos: usize,
    smooth_sum: f64,
    use_true_peak: bool,
    peak_window: u32,
    max_delay: u32,
    lookahead: u32,
    frame: u64,
    peak_head: usize,
    peak_count: usize,
    release_gain: f64,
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
        let derived = DerivedOutputParams::from_config(&config, None);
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
            prev_lookahead: derived.lookahead,
            prev_limiter_active: derived.limiter_active,
            lookahead_xfade_left: 0,
            pending_valid_frames: 0,
            serial_pending_valid_frames: 0,
            reprime_pending_on_dry: false,
            limit_threshold: 10f64.powf(-0.1 / 20.),
            pre_peak: 0.,
            post_peak: 0.,
            peak_hold: 0.,
            max_reduction: 0.,
            window_frames: 0,
            limited_frames: 0,
            window_min_envelope: 1.,
            eq: EqState::new(&config),
            eq_tile: vec![0.0_f64; EQ_TILE_FRAMES * channels].into_boxed_slice(),
            config,
            delay: vec![
                0.;
                if derived.max_delay == 0 {
                    0
                } else {
                    (derived.max_delay as usize + 1) * channels
                }
            ],
            pending: vec![
                0.;
                if derived.lookahead == 0 {
                    0
                } else {
                    (derived.lookahead as usize + 1) * channels
                }
            ],
            peaks: vec![
                Peak::default();
                if derived.limiter_active {
                    derived.peak_window as usize + 1
                } else {
                    0
                }
            ],
            tp_history: vec![
                0.0_f32;
                if derived.use_true_peak {
                    channels * TRUE_PEAK_RING_SLOTS
                } else {
                    0
                }
            ],
            tp_write_pos: 0,
            tp_silent_frames: TRUE_PEAK_TAPS_PER_PHASE,
            tp_wide_frames: 0,
            smooth_buf: vec![1.; derived.smooth_len],
            smooth_len: derived.smooth_len,
            smooth_pos: 0,
            smooth_sum: derived.smooth_len as f64,
            use_true_peak: derived.use_true_peak,
            peak_window: derived.peak_window,
            max_delay: derived.max_delay,
            lookahead: derived.lookahead,
            frame: 0,
            peak_head: 0,
            peak_count: 0,
            release_gain: 1.,
            envelope: 1.,
            release: derived.release,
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
        let tp_needed = channels * TRUE_PEAK_RING_SLOTS;
        if self.tp_history.len() < tp_needed {
            self.tp_history.resize(tp_needed, 0.0_f32);
        }
        let smooth_needed = LIVE_MAX_LOOKAHEAD_FRAMES + 1;
        if self.smooth_buf.len() < smooth_needed {
            self.smooth_buf.resize(smooth_needed, 1.);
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
            || self.eq.xfade_left != 0
            || self.eq.has_pending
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

    fn prime_limiter_state_from_pending(
        &mut self,
        derived: DerivedOutputParams,
        ceiling: f64,
        holding_full_bypass: bool,
        preserve_release_gain: bool,
    ) {
        self.peak_head = 0;
        self.peak_count = 0;
        self.tp_history.fill(0.0);
        self.tp_write_pos = 0;
        self.tp_silent_frames = TRUE_PEAK_TAPS_PER_PHASE;
        self.tp_wide_frames = 0;
        let smooth_seed = if preserve_release_gain {
            self.release_gain.clamp(0.0, 1.0)
        } else {
            self.release_gain = 1.0;
            self.envelope = 1.0;
            1.0
        };
        let smooth_len = derived.smooth_len;
        self.smooth_buf[..smooth_len].fill(smooth_seed);
        self.smooth_pos = 0;
        self.smooth_sum = smooth_seed * smooth_len as f64;
        self.envelope = if smooth_len == 0 {
            self.release_gain.clamp(0.0, 1.0)
        } else {
            smooth_seed
        };

        if !derived.limiter_active || derived.lookahead == 0 {
            return;
        }
        let channels = self.channels();
        if self.pending.is_empty() || self.peaks.is_empty() {
            return;
        }
        let pending_len = self.pending.len() / channels;
        if pending_len == 0 {
            return;
        }
        let valid_frames = if holding_full_bypass {
            self.serial_pending_valid_frames
        } else {
            self.pending_valid_frames
        };
        let max_avail = (valid_frames.min(self.frame) as usize).min(pending_len);
        if max_avail == 0 {
            return;
        }
        let tp_warm = if derived.use_true_peak {
            TRUE_PEAK_TAPS_PER_PHASE
        } else {
            0
        };
        let replay_frames =
            max_avail.min(derived.peak_window as usize + smooth_len.max(1) + tp_warm);
        let start_frame = self.frame - replay_frames as u64;
        for f in start_frame..self.frame {
            let read = (f % pending_len as u64) as usize * channels;
            let peak = if derived.use_true_peak {
                true_peak_4x_frame(
                    &mut self.tp_history,
                    &mut self.tp_write_pos,
                    &mut self.tp_silent_frames,
                    &mut self.tp_wide_frames,
                    &self.pending[read..read + channels],
                )
            } else {
                self.pending[read..read + channels]
                    .iter()
                    .map(|&x| (x as f64).abs())
                    .fold(0.0_f64, f64::max)
            };
            let oldest = f.saturating_sub(derived.peak_window as u64);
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
                index: f,
                value: peak,
            };
            self.peak_count += 1;
            let maximum = self.peaks[self.peak_head].value;
            let target = if maximum > ceiling {
                ceiling / maximum
            } else {
                1.0
            };
            self.release_gain =
                target.min(derived.release * self.release_gain + (1.0 - derived.release));
            if smooth_len > 0 {
                let old = self.smooth_buf[self.smooth_pos];
                self.smooth_buf[self.smooth_pos] = self.release_gain;
                self.smooth_pos += 1;
                if self.smooth_pos == smooth_len {
                    self.smooth_pos = 0;
                    self.smooth_sum = self.smooth_buf[..smooth_len].iter().sum();
                } else {
                    self.smooth_sum += self.release_gain - old;
                }
                self.envelope = (self.smooth_sum / smooth_len as f64).clamp(0.0, 1.0);
            } else {
                self.envelope = self.release_gain;
            }
        }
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
        let was_limiter_active = self.config.limiter != 0 && !was_bypassed;
        let holding_full_bypass = self.bypass_mix == 1.0;
        let wet_limiter_was_running = self.config.limiter != 0 && !holding_full_bypass;
        let derived = DerivedOutputParams::from_config(
            &next,
            Some(LiveBufferLimits {
                tp_history_len: self.tp_history.len(),
                peaks_len: self.peaks.len(),
                smooth_buf_len: self.smooth_buf.len(),
            }),
        );
        if was_bypassed != now_bypassed {
            self.target_bypass_mix = if now_bypassed { 1.0 } else { 0.0 };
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
        if !now_bypassed {
            self.reprime_pending_on_dry = false;
        }
        if delay_changed {
            if holding_full_bypass {
                // Already fully dry: flush serial bypass-exit readiness so pending only counts
                // samples from the new delay tap; bypass_mix handles dry-to-wet crossfade once primed.
                self.serial_pending_valid_frames = 0;
                self.prev_delay_frames = next.delay_frames;
                self.delay_xfade_left = 0;
                self.reprime_pending_on_dry = false;
            } else {
                // Wet path is still audible (including during bypass entry): preserve valid
                // delay/pending history and crossfade from the previous valid tap.
                let current_max_delay = if self.max_delay > 0 {
                    self.max_delay
                } else {
                    self.config.delay_frames[..channels]
                        .iter()
                        .copied()
                        .max()
                        .unwrap_or(0)
                };
                let still_deferring_delay = self.delay_xfade_left == XFADE_FRAMES
                    && self.delay_valid_frames < current_max_delay as u64;
                if !still_deferring_delay {
                    self.prev_delay_frames = self.config.delay_frames;
                }
                self.delay_xfade_left = XFADE_FRAMES;
                if now_bypassed {
                    self.reprime_pending_on_dry = true;
                }
            }
        } else if !now_bypassed && holding_full_bypass {
            self.prev_delay_frames = next.delay_frames;
            self.delay_xfade_left = 0;
        }

        if derived.lookahead != self.lookahead
            || next.limiter != self.config.limiter
            || derived.limiter_active != was_limiter_active
            || derived.use_true_peak != self.use_true_peak
            || derived.peak_window != self.peak_window
            || derived.smooth_len != self.smooth_len
        {
            if !now_bypassed && holding_full_bypass {
                // Exiting full bypass: bypass_mix holds dry until delay and pending are primed,
                // then crossfades directly to the primed wet tap without a redundant lookahead xfade.
                self.prev_lookahead = derived.lookahead;
                self.prev_limiter_active = derived.limiter_active;
                self.lookahead_xfade_left = 0;
            } else {
                let still_deferring_la = self.lookahead_xfade_left == XFADE_FRAMES
                    && self.pending_valid_frames < self.lookahead as u64;
                if !still_deferring_la {
                    self.prev_lookahead = self.lookahead;
                    self.prev_limiter_active = wet_limiter_was_running;
                }
                self.lookahead_xfade_left = XFADE_FRAMES;
            }
            self.prime_limiter_state_from_pending(
                derived,
                next.ceiling,
                holding_full_bypass,
                wet_limiter_was_running && next.limiter != 0,
            );
        }

        if !self.config.eq_config_equal(&next) {
            self.eq.update(&next, !holding_full_bypass);
        }

        self.max_delay = derived.max_delay;
        self.lookahead = derived.lookahead;
        self.use_true_peak = derived.use_true_peak;
        self.peak_window = derived.peak_window;
        self.smooth_len = derived.smooth_len;
        self.release = derived.release;
        self.config = next;
        if let Some(m) = self.meter.as_ref() {
            m.update_config(
                self.config.master,
                self.config.ceiling,
                self.lookahead,
                self.use_true_peak,
            );
        }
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
        if self.config.bypass != 0 && self.bypass_mix == 1.0 {
            if self.live.is_some() && frames > 0 {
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
                let mut delay_write = if use_delay_ring {
                    (self.frame % delay_len as u64) as usize
                } else {
                    0
                };
                let bypass_max_delay = self.config.delay_frames[..channels]
                    .iter()
                    .copied()
                    .max()
                    .unwrap_or(0);
                let use_pending_ring = !self.pending.is_empty();
                let pending_len = if use_pending_ring {
                    self.pending.len() / channels
                } else {
                    1
                };
                let mut pending_write = if use_pending_ring {
                    (self.frame % pending_len as u64) as usize
                } else {
                    0
                };
                for frame in samples.chunks_exact(channels) {
                    if self.boost_db != target_boost {
                        self.boost_db +=
                            (target_boost - self.boost_db).clamp(-12. / 2400., 12. / 2400.);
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
                    let eq_active = self.eq.needs_processing();
                    let eq_xfade_t = if self.eq.xfade_left > 0 {
                        (XFADE_FRAMES - self.eq.xfade_left + 1) as f64 / XFADE_FRAMES as f64
                    } else {
                        1.0
                    };
                    let mut aligned = [0f32; 32];
                    let delay_ready;
                    if use_delay_ring {
                        let base = delay_write * channels;
                        delay_ready = self.delay_valid_frames >= bypass_max_delay as u64;
                        for (ch, &s) in frame.iter().enumerate() {
                            if self.current_trim[ch] != self.config.trim[ch] {
                                let delta = self.config.trim[ch] - self.current_trim[ch];
                                if delta.abs() <= self.trim_step[ch] {
                                    self.current_trim[ch] = self.config.trim[ch];
                                } else {
                                    self.current_trim[ch] +=
                                        delta.clamp(-self.trim_step[ch], self.trim_step[ch]);
                                }
                            }
                            let dry_s = if s.is_finite() { s } else { 0.0 };
                            let gain = self.current_master * self.current_trim[ch] * boost;
                            let value = if gain == 1. && !eq_active {
                                dry_s
                            } else {
                                let scaled = dry_s as f64 * gain;
                                let eq_out = if eq_active {
                                    self.eq.process_sample(ch, scaled, eq_xfade_t)
                                } else {
                                    scaled
                                };
                                if eq_out.is_finite() && eq_out.abs() <= f32::MAX as f64 {
                                    eq_out as f32
                                } else {
                                    0.0
                                }
                            };
                            self.delay[base + ch] = value;
                            let delay = self.config.delay_frames[ch] as usize;
                            if delay as u64 <= self.delay_valid_frames {
                                let read = if delay_write >= delay {
                                    delay_write - delay
                                } else {
                                    delay_write + delay_len - delay
                                };
                                aligned[ch] = self.delay[read * channels + ch];
                            }
                        }
                        self.delay_valid_frames = self.delay_valid_frames.saturating_add(1);
                        delay_write += 1;
                        if delay_write == delay_len {
                            delay_write = 0;
                        }
                    } else {
                        delay_ready = true;
                        for (ch, &s) in frame.iter().enumerate() {
                            if self.current_trim[ch] != self.config.trim[ch] {
                                let delta = self.config.trim[ch] - self.current_trim[ch];
                                if delta.abs() <= self.trim_step[ch] {
                                    self.current_trim[ch] = self.config.trim[ch];
                                } else {
                                    self.current_trim[ch] +=
                                        delta.clamp(-self.trim_step[ch], self.trim_step[ch]);
                                }
                            }
                            let dry_s = if s.is_finite() { s } else { 0.0 };
                            let gain = self.current_master * self.current_trim[ch] * boost;
                            aligned[ch] = if gain == 1. && !eq_active {
                                dry_s
                            } else {
                                let scaled = dry_s as f64 * gain;
                                let eq_out = if eq_active {
                                    self.eq.process_sample(ch, scaled, eq_xfade_t)
                                } else {
                                    scaled
                                };
                                if eq_out.is_finite() && eq_out.abs() <= f32::MAX as f64 {
                                    eq_out as f32
                                } else {
                                    0.0
                                }
                            };
                        }
                    }
                    self.eq.finish_frame();
                    if use_pending_ring {
                        let base = pending_write * channels;
                        self.pending[base..base + channels].copy_from_slice(&aligned[..channels]);
                        self.pending_valid_frames = self.pending_valid_frames.saturating_add(1);
                        if delay_ready {
                            self.serial_pending_valid_frames =
                                self.serial_pending_valid_frames.saturating_add(1);
                        } else {
                            self.serial_pending_valid_frames = 0;
                        }
                        pending_write += 1;
                        if pending_write == pending_len {
                            pending_write = 0;
                        }
                    }
                }
            }
            self.frame += frames as u64;
            self.has_input |= frames > 0;
            return Ok(());
        }
        if self.config.neutral() && settled && self.live.is_none() {
            if samples.iter().any(|s| !s.is_finite()) {
                return Err("Invalid output sample".into());
            }
            self.frame += frames as u64;
            self.has_input |= frames > 0;
            return Ok(());
        }
        let max_master = self.current_master.max(self.config.master);
        let mut max_gain = [0.0_f64; 32];
        for ch in 0..channels {
            max_gain[ch] = max_master * self.current_trim[ch].max(self.config.trim[ch]);
        }
        let max_gain = &max_gain[..channels];
        for frame in samples.chunks_exact(channels) {
            for (ch, &s) in frame.iter().enumerate() {
                let value = (s as f64) * max_gain[ch];
                if !s.is_finite() || !value.is_finite() || value.abs() > f32::MAX as f64 {
                    return Err("Invalid output sample".into());
                }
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
    #[inline]
    fn ring_sub(write: usize, offset: usize, len: usize) -> usize {
        if write >= offset {
            write - offset
        } else {
            write + len - offset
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
        let mut pending_write = if use_pending_ring {
            (self.frame % pending_len as u64) as usize
        } else {
            0
        };
        let active_max_delay = if self.max_delay > 0 {
            self.max_delay
        } else {
            self.config.delay_frames[..channels]
                .iter()
                .copied()
                .max()
                .unwrap_or(0)
        };
        let need_scalar_peak = (self.config.limiter != 0 && !self.use_true_peak)
            || (self.config.limiter == 0 && self.meter.is_some());
        let steady_eq = self.eq.xfade_left == 0
            && !self.eq.has_pending
            && self.eq.banks[self.eq.active_bank].active;
        let peaks_len = self.peaks.len();
        let bypass_step = 1.0 / XFADE_FRAMES as f64;
        let mut tile_boost_db = [0.0_f64; EQ_TILE_FRAMES];

        for tile in samples.chunks_mut(EQ_TILE_FRAMES * channels) {
            let tile_frames = tile.len() / channels;
            if steady_eq {
                let eq_buf = &mut self.eq_tile[..tile_frames * channels];
                let gains_settled = self.boost_db == target_boost
                    && self.current_master == self.config.master
                    && self.current_trim[..channels] == self.config.trim[..channels];
                if gains_settled {
                    let mut ch_gain = [0.0_f64; 32];
                    for ch in 0..channels {
                        ch_gain[ch] =
                            self.current_master * self.current_trim[ch] * self.boost_linear;
                    }
                    let ch_gain = &ch_gain[..channels];
                    for (src, dst) in tile
                        .chunks_exact(channels)
                        .zip(eq_buf.chunks_exact_mut(channels))
                    {
                        for ch in 0..channels {
                            dst[ch] = src[ch] as f64 * ch_gain[ch];
                        }
                    }
                    tile_boost_db[..tile_frames].fill(self.boost_db);
                } else {
                    for (f_idx, (src, dst)) in tile
                        .chunks_exact(channels)
                        .zip(eq_buf.chunks_exact_mut(channels))
                        .enumerate()
                    {
                        if self.boost_db != target_boost {
                            self.boost_db +=
                                (target_boost - self.boost_db).clamp(-12. / 2400., 12. / 2400.);
                            self.boost_linear = 10f64.powf(self.boost_db / 20.);
                        }
                        tile_boost_db[f_idx] = self.boost_db;
                        if self.current_master != self.config.master {
                            let delta = self.config.master - self.current_master;
                            if delta.abs() <= self.master_step {
                                self.current_master = self.config.master;
                            } else {
                                self.current_master +=
                                    delta.clamp(-self.master_step, self.master_step);
                            }
                        }
                        let boost = self.boost_linear;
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
                            dst[ch] = src[ch] as f64 * gain;
                        }
                    }
                }
                self.eq.banks[self.eq.active_bank].process_block(eq_buf, tile_frames);
            }

            for (f_idx, output) in tile.chunks_exact_mut(channels).enumerate() {
                let mut dry = [0f32; 32];
                let crossfading_bypass =
                    self.bypass_mix != self.target_bypass_mix || self.bypass_mix > 0.0;
                if crossfading_bypass {
                    dry[..channels].copy_from_slice(output);
                }
                let mut eq_active = false;
                let mut eq_xfade_t = 1.0;
                let mut boost = 1.0;
                let frame_boost_db = if steady_eq {
                    tile_boost_db[f_idx]
                } else {
                    if self.boost_db != target_boost {
                        self.boost_db +=
                            (target_boost - self.boost_db).clamp(-12. / 2400., 12. / 2400.);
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
                    boost = self.boost_linear;
                    eq_active = self.eq.needs_processing();
                    eq_xfade_t = if self.eq.xfade_left > 0 {
                        (XFADE_FRAMES - self.eq.xfade_left + 1) as f64 / XFADE_FRAMES as f64
                    } else {
                        1.0
                    };
                    self.boost_db
                };
                let delay_primed = active_max_delay == 0
                    || !use_delay_ring
                    || self.delay_valid_frames >= active_max_delay as u64;
                let serial_pending_primed = self.lookahead == 0
                    || !use_pending_ring
                    || self.serial_pending_valid_frames >= self.lookahead as u64;
                let mut aligned = [0f32; 32];
                let mut aligned_valid = true;
                if !use_delay_ring {
                    if steady_eq {
                        let eq_frame = &self.eq_tile[f_idx * channels..(f_idx + 1) * channels];
                        for ch in 0..channels {
                            let eq_out = eq_frame[ch];
                            aligned[ch] = if eq_out.is_finite() {
                                eq_out.clamp(-(f32::MAX as f64), f32::MAX as f64) as f32
                            } else {
                                0.0
                            };
                        }
                    } else {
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
                            let value = if gain == 1. && !eq_active {
                                output[ch]
                            } else {
                                let gained = output[ch] as f64 * gain;
                                let eq_out = if eq_active {
                                    self.eq.process_sample(ch, gained, eq_xfade_t)
                                } else {
                                    gained
                                };
                                if eq_out.is_finite() {
                                    eq_out.clamp(-(f32::MAX as f64), f32::MAX as f64) as f32
                                } else {
                                    0.0
                                }
                            };
                            aligned[ch] = value;
                        }
                    }
                } else {
                    let write_base = delay_write * channels;
                    let xfade_active = self.delay_xfade_left > 0;
                    let defer_delay_xfade = xfade_active && !delay_primed;
                    let xfade_t = if xfade_active {
                        (XFADE_FRAMES - self.delay_xfade_left + 1) as f64 / XFADE_FRAMES as f64
                    } else {
                        1.0
                    };
                    if steady_eq {
                        let eq_frame = &self.eq_tile[f_idx * channels..(f_idx + 1) * channels];
                        for ch in 0..channels {
                            let eq_out = eq_frame[ch];
                            let value = if eq_out.is_finite() {
                                eq_out.clamp(-(f32::MAX as f64), f32::MAX as f64) as f32
                            } else {
                                0.0
                            };
                            self.delay[write_base + ch] = value;
                        }
                    } else {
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
                            let value = if gain == 1. && !eq_active {
                                output[ch]
                            } else {
                                let gained = output[ch] as f64 * gain;
                                let eq_out = if eq_active {
                                    self.eq.process_sample(ch, gained, eq_xfade_t)
                                } else {
                                    gained
                                };
                                if eq_out.is_finite() {
                                    eq_out.clamp(-(f32::MAX as f64), f32::MAX as f64) as f32
                                } else {
                                    0.0
                                }
                            };
                            self.delay[write_base + ch] = value;
                        }
                    }
                    for ch in 0..channels {
                        let delay = self.config.delay_frames[ch] as usize;
                        let delayed = if defer_delay_xfade {
                            let tap_delay =
                                if self.prev_delay_frames[ch] != self.config.delay_frames[ch] {
                                    self.prev_delay_frames[ch] as usize
                                } else {
                                    delay
                                };
                            if tap_delay as u64 > self.delay_valid_frames {
                                aligned_valid = false;
                                0.0
                            } else {
                                let read = Self::ring_sub(delay_write, tap_delay, delay_len);
                                self.delay[read * channels + ch]
                            }
                        } else {
                            let new_sample = if delay as u64 > self.delay_valid_frames {
                                aligned_valid = false;
                                0.0
                            } else {
                                let read = Self::ring_sub(delay_write, delay, delay_len);
                                self.delay[read * channels + ch]
                            };
                            if xfade_active
                                && self.prev_delay_frames[ch] != self.config.delay_frames[ch]
                            {
                                let old_delay = self.prev_delay_frames[ch] as usize;
                                let old_sample = if old_delay as u64 > self.delay_valid_frames {
                                    aligned_valid = false;
                                    0.0
                                } else {
                                    let read = Self::ring_sub(delay_write, old_delay, delay_len);
                                    self.delay[read * channels + ch]
                                };
                                ((old_sample as f64) * (1.0 - xfade_t)
                                    + (new_sample as f64) * xfade_t)
                                    as f32
                            } else {
                                new_sample
                            }
                        };
                        aligned[ch] = delayed;
                    }
                    if xfade_active && !defer_delay_xfade {
                        self.delay_xfade_left -= 1;
                    }
                    self.delay_valid_frames = self.delay_valid_frames.saturating_add(1);
                    delay_write += 1;
                    if delay_write == delay_len {
                        delay_write = 0;
                    }
                }
                if !steady_eq {
                    self.eq.finish_frame();
                }
                let mut peak = if need_scalar_peak {
                    let mut p = 0.0_f64;
                    for &s in &aligned[..channels] {
                        p = p.max((s as f64).abs());
                    }
                    p
                } else {
                    0.0
                };
                if use_pending_ring
                    && (self.lookahead > 0 || self.lookahead_xfade_left > 0 || self.live.is_some())
                {
                    let write = pending_write * channels;
                    self.pending[write..write + channels].copy_from_slice(&aligned[..channels]);
                }
                let la_xfade_active = self.lookahead_xfade_left > 0;
                let mut defer_la_xfade = false;
                let la_t = if la_xfade_active {
                    (XFADE_FRAMES - self.lookahead_xfade_left + 1) as f64 / XFADE_FRAMES as f64
                } else {
                    1.0
                };
                if self.config.limiter == 0 {
                    if la_xfade_active && use_pending_ring && self.prev_lookahead > 0 {
                        let prev_la = self.prev_lookahead as u64;
                        if self.pending_valid_frames >= prev_la {
                            let old_read = Self::ring_sub(
                                pending_write,
                                self.prev_lookahead as usize,
                                pending_len,
                            ) * channels;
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
                    if self.use_true_peak {
                        peak = true_peak_4x_frame(
                            &mut self.tp_history,
                            &mut self.tp_write_pos,
                            &mut self.tp_silent_frames,
                            &mut self.tp_wide_frames,
                            &aligned[..channels],
                        );
                    }
                    let oldest = self.frame.saturating_sub(self.peak_window as u64);
                    while self.peak_count > 0 && self.peaks[self.peak_head].index < oldest {
                        self.peak_head += 1;
                        if self.peak_head == peaks_len {
                            self.peak_head = 0;
                        }
                        self.peak_count -= 1;
                    }
                    while self.peak_count > 0 {
                        let mut back = self.peak_head + self.peak_count - 1;
                        if back >= peaks_len {
                            back -= peaks_len;
                        }
                        if self.peaks[back].value > peak {
                            break;
                        }
                        self.peak_count -= 1;
                    }
                    let mut next = self.peak_head + self.peak_count;
                    if next >= peaks_len {
                        next -= peaks_len;
                    }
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
                    self.release_gain =
                        target.min(self.release * self.release_gain + (1. - self.release));
                    let smooth_len = self.smooth_len;
                    if smooth_len > 0 {
                        let old = self.smooth_buf[self.smooth_pos];
                        self.smooth_buf[self.smooth_pos] = self.release_gain;
                        self.smooth_pos += 1;
                        if self.smooth_pos == smooth_len {
                            self.smooth_pos = 0;
                            self.smooth_sum = self.smooth_buf[..smooth_len].iter().sum();
                        } else {
                            self.smooth_sum += self.release_gain - old;
                        }
                        self.envelope = (self.smooth_sum / smooth_len as f64).clamp(0., 1.);
                    } else {
                        self.envelope = self.release_gain;
                    }
                    if self.lookahead > 0 {
                        if self.pending_valid_frames < self.lookahead as u64 {
                            if la_xfade_active {
                                defer_la_xfade = true;
                                if self.prev_lookahead == 0 {
                                    if self.prev_limiter_active {
                                        let tap_peak = aligned[..channels]
                                            .iter()
                                            .map(|x| (*x as f64).abs())
                                            .fold(0f64, f64::max);
                                        let tap_env = self.envelope.min(
                                            self.config.ceiling / tap_peak.max(self.config.ceiling),
                                        );
                                        for ch in 0..channels {
                                            output[ch] = (aligned[ch] as f64 * tap_env) as f32;
                                        }
                                    } else {
                                        output.copy_from_slice(&aligned[..channels]);
                                    }
                                } else if self.pending_valid_frames >= self.prev_lookahead as u64 {
                                    let old_read = Self::ring_sub(
                                        pending_write,
                                        self.prev_lookahead as usize,
                                        pending_len,
                                    ) * channels;
                                    if self.prev_limiter_active {
                                        let tap_peak = self.pending[old_read..old_read + channels]
                                            .iter()
                                            .map(|x| (*x as f64).abs())
                                            .fold(0f64, f64::max);
                                        let tap_env = self.envelope.min(
                                            self.config.ceiling / tap_peak.max(self.config.ceiling),
                                        );
                                        for (out, &prev_sample) in output
                                            .iter_mut()
                                            .zip(&self.pending[old_read..old_read + channels])
                                        {
                                            *out = (prev_sample as f64 * tap_env) as f32;
                                        }
                                    } else {
                                        output.copy_from_slice(
                                            &self.pending[old_read..old_read + channels],
                                        );
                                    }
                                } else {
                                    output.fill(0.);
                                }
                            } else {
                                output.fill(0.);
                            }
                        } else {
                            let read =
                                Self::ring_sub(pending_write, self.lookahead as usize, pending_len)
                                    * channels;
                            let delayed_peak = self.pending[read..read + channels]
                                .iter()
                                .map(|x| (*x as f64).abs())
                                .fold(0f64, f64::max);
                            self.envelope = self
                                .envelope
                                .min(self.config.ceiling / delayed_peak.max(self.config.ceiling));
                            let old_tap = if la_xfade_active {
                                let slice = if self.prev_lookahead == 0 {
                                    Some(&aligned[..channels])
                                } else if self.pending_valid_frames >= self.prev_lookahead as u64 {
                                    let old_read = Self::ring_sub(
                                        pending_write,
                                        self.prev_lookahead as usize,
                                        pending_len,
                                    ) * channels;
                                    Some(&self.pending[old_read..old_read + channels])
                                } else {
                                    None
                                };
                                slice.map(|s| {
                                    let old_env = if self.prev_limiter_active {
                                        let old_peak = s
                                            .iter()
                                            .map(|x| (*x as f64).abs())
                                            .fold(0f64, f64::max);
                                        self.envelope.min(
                                            self.config.ceiling / old_peak.max(self.config.ceiling),
                                        )
                                    } else {
                                        1.0
                                    };
                                    (s, old_env)
                                })
                            } else {
                                None
                            };
                            for (ch, (out, &pending_sample)) in output
                                .iter_mut()
                                .zip(&self.pending[read..read + channels])
                                .enumerate()
                            {
                                let new_s = pending_sample as f64 * self.envelope;
                                if la_xfade_active {
                                    let old_s = match old_tap {
                                        Some((slice, old_env)) => slice[ch] as f64 * old_env,
                                        None => 0.0,
                                    };
                                    *out = (old_s * (1.0 - la_t) + new_s * la_t) as f32;
                                } else {
                                    *out = new_s as f32;
                                }
                            }
                        }
                    } else {
                        let old_tap = if la_xfade_active {
                            let slice = if self.prev_lookahead == 0 {
                                Some(&aligned[..channels])
                            } else if use_pending_ring
                                && self.pending_valid_frames >= self.prev_lookahead as u64
                            {
                                let old_read = Self::ring_sub(
                                    pending_write,
                                    self.prev_lookahead as usize,
                                    pending_len,
                                ) * channels;
                                Some(&self.pending[old_read..old_read + channels])
                            } else {
                                None
                            };
                            slice.map(|s| {
                                let old_env = if self.prev_limiter_active {
                                    let old_peak =
                                        s.iter().map(|x| (*x as f64).abs()).fold(0f64, f64::max);
                                    self.envelope.min(
                                        self.config.ceiling / old_peak.max(self.config.ceiling),
                                    )
                                } else {
                                    1.0
                                };
                                (s, old_env)
                            })
                        } else {
                            None
                        };
                        for ch in 0..channels {
                            let new_s = aligned[ch] as f64 * self.envelope;
                            if la_xfade_active {
                                let old_s = match old_tap {
                                    Some((slice, old_env)) => slice[ch] as f64 * old_env,
                                    None => 0.0,
                                };
                                output[ch] = (old_s * (1.0 - la_t) + new_s * la_t) as f32;
                            } else {
                                output[ch] = new_s as f32;
                            }
                        }
                    }
                }
                if la_xfade_active && !defer_la_xfade {
                    self.lookahead_xfade_left -= 1;
                }
                if use_pending_ring {
                    self.pending_valid_frames = self.pending_valid_frames.saturating_add(1);
                    if aligned_valid {
                        self.serial_pending_valid_frames =
                            self.serial_pending_valid_frames.saturating_add(1);
                    } else {
                        self.serial_pending_valid_frames = 0;
                    }
                    pending_write += 1;
                    if pending_write == pending_len {
                        pending_write = 0;
                    }
                }
                if crossfading_bypass {
                    let hold_bypass_exit = self.bypass_mix == 1.0
                        && self.target_bypass_mix < self.bypass_mix
                        && !(delay_primed && serial_pending_primed);
                    if !hold_bypass_exit {
                        let delta = self.target_bypass_mix - self.bypass_mix;
                        if delta.abs() <= bypass_step {
                            self.bypass_mix = self.target_bypass_mix;
                        } else {
                            self.bypass_mix += delta.clamp(-bypass_step, bypass_step);
                        }
                    }
                    let mix = self.bypass_mix;
                    for ch in 0..channels {
                        output[ch] =
                            ((output[ch] as f64) * (1.0 - mix) + (dry[ch] as f64) * mix) as f32;
                    }
                    if self.reprime_pending_on_dry
                        && self.bypass_mix == 1.0
                        && self.target_bypass_mix == 1.0
                    {
                        self.serial_pending_valid_frames = 0;
                        self.delay_xfade_left = 0;
                        self.prev_delay_frames = self.config.delay_frames;
                        self.lookahead_xfade_left = 0;
                        self.prev_lookahead = self.lookahead;
                        self.prev_limiter_active = false;
                        self.reprime_pending_on_dry = false;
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
                            (&m.gain, frame_boost_db),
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
    }
    pub fn finish(&mut self) {
        if !self.finishing {
            self.finishing = true;
            self.tail_left = if self.has_input {
                let eq_tail = if self.target_bypass_mix == 1.0 {
                    if self.bypass_mix == 1.0 {
                        0
                    } else {
                        let wet_frames_left =
                            ((1.0 - self.bypass_mix) * XFADE_FRAMES as f64).ceil() as u32;
                        self.eq.active_tail_frames().min(wet_frames_left)
                    }
                } else {
                    self.eq.active_tail_frames()
                };
                self.max_delay + self.lookahead + eq_tail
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
        let Ok(cfg) = (unsafe { read_config_checked(config) }) else {
            return std::ptr::null_mut();
        };
        Processor::new(cfg)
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
