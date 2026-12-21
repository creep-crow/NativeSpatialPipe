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
    fn default_config_enables_limiter_for_multilane_peaks_and_preserves_unity_gain_below_ceiling() {
        let cfg = Config::default();
        assert_eq!(cfg.limiter, 1);
        assert!(cfg.ceiling > 0.0 && cfg.ceiling < 1.0);
        assert_eq!(cfg.lookahead_frames, 0);
        assert!(!cfg.neutral());

        let mut p = Processor::new(cfg).unwrap();
        // Single-lane nominal audio below ceiling passes at exact unity gain.
        let mut nominal = vec![0.5_f32; 480 * 12];
        let expected_nominal = nominal.clone();
        p.process(&mut nominal).unwrap();
        assert_eq!(nominal, expected_nominal);

        // Multi-lane linearly summed peaks exceeding 0 dBFS stay within ceiling / [-1.0, 1.0].
        let mut multilane = vec![0.0_f32; 480 * 12];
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
}
impl Default for Config {
    fn default() -> Self {
        Self {
            size: std::mem::size_of::<Self>() as u32,
            version: 1,
            channels: 12,
            sample_rate: 48000,
            bypass: 0,
            limiter: 1,
            lookahead_frames: 0,
            reserved: 0,
            master: 1.,
            ceiling: 0.99,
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
pub(crate) const TRUE_PEAK_GROUP_DELAY: u32 = 6;
const TRUE_PEAK_TAPS_PER_PHASE: usize = 12;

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

#[derive(Clone, Copy, Default)]
struct Peak {
    index: u64,
    value: f64,
}
pub struct Processor {
    meter: Option<std::sync::Arc<crate::limiter_control::Meter>>,
    boost_db: f64,
    boost_linear: f64,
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
    tp_history: Vec<f64>,
    smooth_buf: Vec<f64>,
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
        let max_delay = if config.bypass != 0 {
            0
        } else {
            *config.delay_frames[..channels].iter().max().unwrap()
        };
        let limiter_active = config.limiter != 0 && config.bypass == 0;
        let lookahead = if limiter_active {
            config.lookahead_frames
        } else {
            0
        };
        let use_true_peak = limiter_active && lookahead >= TRUE_PEAK_GROUP_DELAY;
        let effective_lookahead = if use_true_peak {
            lookahead - TRUE_PEAK_GROUP_DELAY
        } else {
            0
        };
        let peak_window = if use_true_peak {
            effective_lookahead
        } else {
            lookahead
        };
        let smooth_len = if limiter_active && effective_lookahead > 0 {
            effective_lookahead as usize + 1
        } else {
            0
        };
        Ok(Self {
            meter: None,
            boost_db: 0.,
            boost_linear: 1.,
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
                if limiter_active {
                    peak_window as usize + 1
                } else {
                    0
                }
            ],
            tp_history: vec![
                0.;
                if use_true_peak {
                    channels * TRUE_PEAK_TAPS_PER_PHASE
                } else {
                    0
                }
            ],
            smooth_buf: vec![1.; smooth_len],
            smooth_pos: 0,
            smooth_sum: smooth_len as f64,
            use_true_peak,
            peak_window,
            max_delay,
            lookahead,
            frame: 0,
            peak_head: 0,
            peak_count: 0,
            release_gain: 1.,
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
        let channels = self.channels();
        if !samples.len().is_multiple_of(channels) {
            return Err("Invalid output block".into());
        }
        let frames = samples.len() / channels;
        if self.frame.checked_add(frames as u64).is_none() {
            return Err("Frame overflow".into());
        }
        if self.config.bypass != 0 {
            self.frame += frames as u64;
            self.has_input |= frames > 0;
            return Ok(());
        }
        if self.config.neutral() {
            if samples.iter().any(|s| !s.is_finite()) {
                return Err("Invalid output sample".into());
            }
            self.frame += frames as u64;
            self.has_input |= frames > 0;
            return Ok(());
        }
        for (i, &s) in samples.iter().enumerate() {
            let value = (s as f64) * self.config.master * self.config.trim[i % channels];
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
        let delay_len = self.max_delay as usize + 1;
        let mut delay_write = if self.max_delay == 0 {
            0
        } else {
            (self.frame % delay_len as u64) as usize
        };
        for output in samples.chunks_exact_mut(channels) {
            if self.boost_db != target_boost {
                self.boost_db += (target_boost - self.boost_db).clamp(-12. / 2400., 12. / 2400.);
                self.boost_linear = 10f64.powf(self.boost_db / 20.);
            }
            let boost = self.boost_linear;
            let mut aligned = [0f32; 32];
            let mut peak = 0f64;
            if self.max_delay == 0 {
                for ch in 0..channels {
                    let gain = self.config.master * self.config.trim[ch] * boost;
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
                for ch in 0..channels {
                    let gain = self.config.master * self.config.trim[ch] * boost;
                    let value = if gain == 1. {
                        output[ch]
                    } else {
                        (output[ch] as f64 * gain) as f32
                    };
                    self.delay[write_base + ch] = value;
                    let delay = self.config.delay_frames[ch] as usize;
                    let read = if delay_write >= delay {
                        delay_write - delay
                    } else {
                        delay_write + delay_len - delay
                    };
                    let delayed = self.delay[read * channels + ch];
                    aligned[ch] = delayed;
                    peak = peak.max((delayed as f64).abs());
                }
                delay_write += 1;
                if delay_write == delay_len {
                    delay_write = 0;
                }
            }
            if self.config.limiter == 0 {
                output.copy_from_slice(&aligned[..channels]);
            } else {
                if self.use_true_peak {
                    peak = 0.0;
                    for (ch, &sample) in aligned.iter().enumerate().take(channels) {
                        let base = ch * TRUE_PEAK_TAPS_PER_PHASE;
                        let hist = &mut self.tp_history[base..base + TRUE_PEAK_TAPS_PER_PHASE];
                        peak = peak.max(true_peak_4x_sample(hist, sample as f64));
                    }
                }
                let oldest = self.frame.saturating_sub(self.peak_window as u64);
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
                self.release_gain =
                    target.min(self.release * self.release_gain + (1. - self.release));
                let smooth_len = self.smooth_buf.len();
                if smooth_len > 0 {
                    let old = self.smooth_buf[self.smooth_pos];
                    self.smooth_buf[self.smooth_pos] = self.release_gain;
                    self.smooth_pos += 1;
                    if self.smooth_pos == smooth_len {
                        self.smooth_pos = 0;
                        self.smooth_sum = self.smooth_buf.iter().sum();
                    } else {
                        self.smooth_sum += self.release_gain - old;
                    }
                    self.envelope = (self.smooth_sum / smooth_len as f64).clamp(0., 1.);
                } else {
                    self.envelope = self.release_gain;
                }
                if self.lookahead > 0 {
                    let length = self.lookahead as u64 + 1;
                    let write = (self.frame % length) as usize * channels;
                    self.pending[write..write + channels].copy_from_slice(&aligned[..channels]);
                    if self.frame < self.lookahead as u64 {
                        output.fill(0.);
                    } else {
                        let read =
                            ((self.frame - self.lookahead as u64) % length) as usize * channels;
                        let delayed_peak = self.pending[read..read + channels]
                            .iter()
                            .map(|x| (*x as f64).abs())
                            .fold(0f64, f64::max);
                        self.envelope = self
                            .envelope
                            .min(self.config.ceiling / delayed_peak.max(self.config.ceiling));
                        for (out, &pending_sample) in
                            output.iter_mut().zip(&self.pending[read..read + channels])
                        {
                            *out = (pending_sample as f64 * self.envelope) as f32;
                        }
                    }
                } else {
                    for ch in 0..channels {
                        output[ch] = (aligned[ch] as f64 * self.envelope) as f32;
                    }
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
