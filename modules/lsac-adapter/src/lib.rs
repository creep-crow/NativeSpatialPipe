//! Experimental measured-device 12-to-2 FIR renderer; loaded before capture.
use rustfft::{Fft, FftPlanner, num_complex::Complex32 as C};
use std::sync::Arc;
/// Identical post-render stage shared by ROAR and LIRA virtual 7.1.4 output.
pub struct Stage {
    filters: Filters,
    bass: Option<crate::virtual_bass::VirtualBass>,
    n: usize,
}
impl Stage {
    pub fn alignment_delay(&self) -> usize {
        self.filters.alignment_delay + self.bass.as_ref().map_or(0, |b| b.latency_frames())
    }
    pub fn new(
        path: &str,
        n: usize,
        bass: bool,
        amount: f64,
        highpass: f64,
    ) -> Result<Self, String> {
        Ok(Self {
            filters: Filters::load(path, n)?,
            bass: if bass {
                Some(crate::virtual_bass::VirtualBass::new(n, amount, highpass)?)
            } else {
                None
            },
            n,
        })
    }
    pub fn process(&mut self, input: &mut [f32]) -> &[f32] {
        if let Some(bass) = &mut self.bass {
            bass.process(input, self.n);
        }
        self.filters.process(input)
    }
    pub fn tail_frames(&self) -> usize {
        self.filters.taps - 1
            + self
                .bass
                .as_ref()
                .map_or(0, |b| 10 * self.n + b.latency_frames())
    }
    pub fn tail(&mut self) -> Vec<f32> {
        if self.bass.is_none() {
            return self.filters.tail();
        }
        let mut remain = self.tail_frames();
        let mut out = Vec::with_capacity(remain * 2);
        let mut zero = vec![0.; 12 * self.n];
        while remain > 0 {
            zero.fill(0.);
            let n = self.n;
            let pcm = self.process(&mut zero);
            let take = remain.min(n);
            for i in 0..take {
                out.push(pcm[i]);
                out.push(pcm[n + i]);
            }
            remain -= take;
        }
        out
    }
}
pub struct Filters {
    fft: Arc<dyn Fft<f32>>,
    ifft: Arc<dyn Fft<f32>>,
    h: Vec<Vec<C>>,
    history: Vec<Vec<f32>>,
    x: Vec<Vec<C>>,
    sum: Vec<C>,
    scratch: Vec<C>,
    output: Vec<f32>,
    n: usize,
    size: usize,
    taps: usize,
    alignment_delay: usize,
}
impl Filters {
    pub fn load(path: &str, n: usize) -> Result<Self, String> {
        let data = std::fs::read(path).map_err(|e| e.to_string())?;
        if data.len() < 24 || &data[..8] != b"NSPNBF01" {
            return Err("Notebook filter header".into());
        }
        let word = |at| u32::from_le_bytes(data[at..at + 4].try_into().unwrap()) as usize;
        let taps = word(16);
        if word(8) != 48000
            || word(12) != 12
            || word(20) != 0
            || !(32..=4096).contains(&taps)
            || data.len() != 24 + 24 * taps * 4
        {
            return Err("Notebook filter dimensions".into());
        }
        let size = (n + taps - 1).next_power_of_two();
        let mut planner = FftPlanner::new();
        let fft = planner.plan_fft_forward(size);
        let ifft = planner.plan_fft_inverse(size);
        let mut h = Vec::with_capacity(24);
        let mut direct_energy = vec![0f32; taps];
        for k in 0..24 {
            let mut v = vec![C::default(); size];
            let mut l1 = 0.;
            for t in 0..taps {
                let at = 24 + (k * taps + t) * 4;
                let f = f32::from_le_bytes(data[at..at + 4].try_into().unwrap());
                if !f.is_finite() {
                    return Err("Nonfinite notebook filter".into());
                }
                l1 += f.abs();
                v[t].re = f;
                if k == 0 || k == 13 {
                    direct_energy[t] += f * f;
                }
            }
            if l1 > 32. {
                return Err("Notebook filter gain exceeds bound".into());
            }
            fft.process(&mut v);
            h.push(v);
        }
        let scratch_len = fft
            .get_inplace_scratch_len()
            .max(ifft.get_inplace_scratch_len());
        let alignment_delay = direct_energy
            .iter()
            .enumerate()
            .max_by(|a, b| a.1.total_cmp(b.1))
            .map(|(i, _)| i)
            .unwrap_or(0);
        Ok(Self {
            fft,
            ifft,
            h,
            history: vec![vec![0.; taps - 1]; 12],
            x: vec![vec![C::default(); size]; 12],
            sum: vec![C::default(); size],
            scratch: vec![C::default(); scratch_len],
            output: vec![0.; 2 * n],
            n,
            size,
            taps,
            alignment_delay,
        })
    }
    /// Planar input and output, zero allocations on the render worker.
    pub fn process(&mut self, input: &[f32]) -> &[f32] {
        let keep = self.taps - 1;
        for c in 0..12 {
            let v = &mut self.x[c];
            v.fill(C::default());
            for (dst, &src) in v[..keep].iter_mut().zip(&self.history[c]) {
                dst.re = src;
            }
            for t in 0..self.n {
                v[keep + t].re = input[c * self.n + t];
            }
            // Last keep samples of history concatenated with this block.
            if self.n >= keep {
                self.history[c]
                    .copy_from_slice(&input[c * self.n + self.n - keep..(c + 1) * self.n]);
            } else {
                self.history[c].copy_within(self.n.., 0);
                self.history[c][keep - self.n..]
                    .copy_from_slice(&input[c * self.n..(c + 1) * self.n]);
            }
            self.fft.process_with_scratch(v, &mut self.scratch);
        }
        for ear in 0..2 {
            self.sum.fill(C::default());
            for c in 0..12 {
                for k in 0..self.size {
                    self.sum[k] += self.x[c][k] * self.h[ear * 12 + c][k];
                }
            }
            self.ifft
                .process_with_scratch(&mut self.sum, &mut self.scratch);
            for t in 0..self.n {
                self.output[ear * self.n + t] = self.sum[keep + t].re / self.size as f32;
            }
        }
        &self.output
    }
    pub fn tail(&mut self) -> Vec<f32> {
        let zero = vec![0.; 12 * self.n];
        let mut result = Vec::new();
        let mut remain = self.taps - 1;
        while remain > 0 {
            let n = self.n;
            let pcm = self.process(&zero);
            let take = remain.min(n);
            for i in 0..take {
                result.push(pcm[i]);
                result.push(pcm[n + i]);
            }
            remain -= take;
        }
        result
    }
}

pub mod loudness;
mod virtual_bass;

#[cfg(test)]
mod tests {
    use super::*;

    fn write_test_filter(taps: usize, peak_tap: usize) -> std::path::PathBuf {
        let path = std::env::temp_dir().join(format!(
            "nsp_lsac_test_{}_{}_{}.nbf",
            std::process::id(),
            taps,
            peak_tap
        ));
        let mut bytes = Vec::with_capacity(24 + 24 * taps * 4);
        bytes.extend_from_slice(b"NSPNBF01");
        bytes.extend_from_slice(&48000u32.to_le_bytes());
        bytes.extend_from_slice(&12u32.to_le_bytes());
        bytes.extend_from_slice(&(taps as u32).to_le_bytes());
        bytes.extend_from_slice(&0u32.to_le_bytes());
        for k in 0..24 {
            for t in 0..taps {
                let sample = if (k == 0 || k == 13) && t == peak_tap {
                    1.0f32
                } else {
                    0.0f32
                };
                bytes.extend_from_slice(&sample.to_le_bytes());
            }
        }
        std::fs::write(&path, bytes).unwrap();
        path
    }

    #[test]
    fn stage_alignment_delay_and_tail_include_active_virtual_bass_latency() {
        let path = write_test_filter(64, 17);
        let path_str = path.to_str().unwrap();

        let off = Stage::new(path_str, 480, false, 0.25, 130.0).unwrap();
        assert_eq!(off.alignment_delay(), 17);
        assert_eq!(off.tail_frames(), 63);

        let bypassed = Stage::new(path_str, 480, true, 0.0, 0.0).unwrap();
        assert_eq!(bypassed.alignment_delay(), 17);
        assert_eq!(bypassed.tail_frames(), 63 + 10 * 480);

        let mut active = Stage::new(path_str, 480, true, 0.25, 130.0).unwrap();
        let vb_latency = crate::virtual_bass::VirtualBass::new(480, 0.25, 130.0)
            .unwrap()
            .latency_frames();
        assert!(vb_latency > 0 && vb_latency < 336);
        assert_eq!(active.alignment_delay(), 17 + vb_latency);
        assert_eq!(active.tail_frames(), 63 + 10 * 480 + vb_latency);
        let tail = active.tail();
        assert_eq!(tail.len(), active.tail_frames() * 2);

        let _ = std::fs::remove_file(path);
    }

    fn assert_overlap_save_delay_continuity(taps: usize, peak_tap: usize, n: usize, blocks: usize) {
        let path = write_test_filter(taps, peak_tap);
        let mut filters = Filters::load(path.to_str().unwrap(), n).unwrap();

        let total = blocks * n;
        let ch0: Vec<f32> = (0..total).map(|i| ((i + 1) as f32) * 0.01).collect();
        let ch1: Vec<f32> = (0..total).map(|i| -((i + 1) as f32) * 0.005).collect();
        let mut input = vec![0.0f32; 12 * n];

        for b in 0..blocks {
            input.fill(0.0);
            let base = b * n;
            input[..n].copy_from_slice(&ch0[base..base + n]);
            input[n..2 * n].copy_from_slice(&ch1[base..base + n]);

            let out = filters.process(&input);
            for t in 0..n {
                let global_t = base + t;
                let expected_l = if global_t >= peak_tap {
                    ch0[global_t - peak_tap]
                } else {
                    0.0
                };
                let expected_r = if global_t >= peak_tap {
                    ch1[global_t - peak_tap]
                } else {
                    0.0
                };
                assert!(
                    (out[t] - expected_l).abs() < 1e-4,
                    "left mismatch at n={n}, global_t={global_t}: got {}, expected {expected_l}",
                    out[t]
                );
                assert!(
                    (out[n + t] - expected_r).abs() < 1e-4,
                    "right mismatch at n={n}, global_t={global_t}: got {}, expected {expected_r}",
                    out[n + t]
                );
            }
        }

        let tail = filters.tail();
        assert_eq!(tail.len(), (taps - 1) * 2);
        for t in 0..(taps - 1) {
            let global_t = total + t;
            let expected_l = if global_t >= peak_tap && global_t - peak_tap < total {
                ch0[global_t - peak_tap]
            } else {
                0.0
            };
            let expected_r = if global_t >= peak_tap && global_t - peak_tap < total {
                ch1[global_t - peak_tap]
            } else {
                0.0
            };
            assert!(
                (tail[2 * t] - expected_l).abs() < 1e-4,
                "tail left mismatch at n={n}, t={t}: got {}, expected {expected_l}",
                tail[2 * t]
            );
            assert!(
                (tail[2 * t + 1] - expected_r).abs() < 1e-4,
                "tail right mismatch at n={n}, t={t}: got {}, expected {expected_r}",
                tail[2 * t + 1]
            );
        }

        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn filters_process_preserves_history_when_block_exceeds_keep() {
        // taps = 64 => keep = 63; n = 96 > keep exercises the self.n >= keep branch.
        assert_overlap_save_delay_continuity(64, 40, 96, 4);
    }

    #[test]
    fn filters_process_preserves_history_when_block_shorter_than_keep() {
        // taps = 64 => keep = 63; n = 16 < keep exercises the shift + append branch.
        assert_overlap_save_delay_continuity(64, 50, 16, 8);
    }
}
