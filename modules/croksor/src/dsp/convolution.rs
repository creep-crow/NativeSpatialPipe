//! Zero-latency uniform partitioned overlap-save (UPOLS) multichannel FIR convolver.
//!
//! Architecture:
//! - Control thread reads and validates 48 kHz WAV impulse responses (16/24/32-bit PCM and
//!   32-bit IEEE float, up to 65,536 taps per channel), applies gain, checks finiteness and
//!   L1 norm bounds, and pre-computes partitioned FFT spectra with `rustfft`.
//! - Partition 0 (`h[0..PART_SIZE]`) executes directly in the time domain so algorithmic
//!   latency is strictly 0 samples regardless of the caller's audio block size.
//! - Partitions `1..P` execute via overlap-save FFT (`FFT_SIZE = 2 * PART_SIZE`) using the
//!   conjugate-symmetric half-spectrum (`HALF_BINS = PART_SIZE + 1`) frequency-domain delay line.
//! - Audio thread performs zero heap allocations, zero deallocations, zero file I/O, and
//!   zero mutex waits during `process_frame` and `reset`.

use rustfft::{Fft, FftPlanner, num_complex::Complex32};
use std::{
    path::Path,
    sync::{
        Mutex,
        atomic::{AtomicPtr, Ordering},
    },
};

pub const CONVOLUTION_SAMPLE_RATE: u32 = 48_000;
pub const MAX_CONVOLUTION_TAPS: usize = 65_536;
pub const MAX_CONVOLUTION_CHANNELS: usize = 32;
pub const MAX_CONVOLUTION_GAIN_DB: f64 = 24.0;
pub const MIN_CONVOLUTION_GAIN_DB: f64 = -24.0;
pub const MAX_CONVOLUTION_L1_NORM: f64 = 32.0;

/// Partition size `B` (FFT size `N = 2 * B = 512`, half-spectrum bins `N/2 + 1 = 257`).
pub const PART_SIZE: usize = 256;
pub const FFT_SIZE: usize = PART_SIZE * 2;
pub const HALF_BINS: usize = PART_SIZE + 1;

/// Actionable FFI error codes for convolution loading & validation.
pub const ERR_INVALID_ARG: i32 = -22;
pub const ERR_FILE_IO: i32 = -101;
pub const ERR_INVALID_WAV: i32 = -102;
pub const ERR_UNSUPPORTED_SAMPLE_RATE: i32 = -103;
pub const ERR_UNSUPPORTED_FORMAT: i32 = -104;
pub const ERR_CHANNEL_MISMATCH: i32 = -105;
pub const ERR_INVALID_TAP_COUNT: i32 = -106;
pub const ERR_NON_FINITE_SAMPLE: i32 = -107;
pub const ERR_EXCESSIVE_GAIN: i32 = -108;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConvolutionError {
    pub code: i32,
    pub message: String,
}

impl ConvolutionError {
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
}

impl std::fmt::Display for ConvolutionError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{} (code {})", self.message, self.code)
    }
}

/// Decoded WAV impulse response buffer (planar: `channels[ch][tap]`).
#[derive(Debug, Clone)]
pub struct WavImpulse {
    #[cfg_attr(not(test), allow(dead_code))]
    pub sample_rate: u32,
    pub channels: Vec<Vec<f32>>,
    #[cfg_attr(not(test), allow(dead_code))]
    pub taps: usize,
}

const WAVE_FORMAT_PCM: u16 = 0x0001;
const WAVE_FORMAT_IEEE_FLOAT: u16 = 0x0003;
const WAVE_FORMAT_EXTENSIBLE: u16 = 0xFFFE;

const KSDATAFORMAT_SUBTYPE_PCM: [u8; 16] = [
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
];
const KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: [u8; 16] = [
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
];

#[derive(Clone, Copy, PartialEq, Eq)]
enum SampleFormat {
    Pcm16,
    Pcm24,
    Pcm32,
    Float32,
}

/// Parses and validates a 48 kHz WAV impulse response from raw bytes on the control thread.
pub fn parse_wav_bytes(bytes: &[u8]) -> Result<WavImpulse, ConvolutionError> {
    if bytes.len() < 12 || &bytes[0..4] != b"RIFF" || &bytes[8..12] != b"WAVE" {
        return Err(ConvolutionError::new(
            ERR_INVALID_WAV,
            "Invalid WAV header: expected RIFF/WAVE",
        ));
    }

    let mut fmt_channels: Option<usize> = None;
    let mut fmt_sample_rate: Option<u32> = None;
    let mut fmt_sample_format: Option<SampleFormat> = None;
    let mut fmt_block_align: Option<usize> = None;
    let mut data_slice: Option<&[u8]> = None;

    let mut pos = 12usize;
    while pos + 8 <= bytes.len() {
        let chunk_id = &bytes[pos..pos + 4];
        let chunk_size = u32::from_le_bytes(bytes[pos + 4..pos + 8].try_into().unwrap()) as usize;
        let payload_start = pos + 8;
        let payload_end = payload_start.saturating_add(chunk_size);
        if payload_end > bytes.len() {
            return Err(ConvolutionError::new(
                ERR_INVALID_WAV,
                "Truncated WAV chunk payload",
            ));
        }
        let payload = &bytes[payload_start..payload_end];

        if chunk_id == b"fmt " {
            if payload.len() < 16 {
                return Err(ConvolutionError::new(
                    ERR_INVALID_WAV,
                    "WAV fmt chunk too short",
                ));
            }
            let format_tag = u16::from_le_bytes(payload[0..2].try_into().unwrap());
            let channels = u16::from_le_bytes(payload[2..4].try_into().unwrap()) as usize;
            let sample_rate = u32::from_le_bytes(payload[4..8].try_into().unwrap());
            let block_align = u16::from_le_bytes(payload[12..14].try_into().unwrap()) as usize;
            let bits_per_sample = u16::from_le_bytes(payload[14..16].try_into().unwrap());

            if channels == 0 || channels > MAX_CONVOLUTION_CHANNELS {
                return Err(ConvolutionError::new(
                    ERR_CHANNEL_MISMATCH,
                    format!("Unsupported WAV channel count: {channels}"),
                ));
            }
            if sample_rate != CONVOLUTION_SAMPLE_RATE {
                return Err(ConvolutionError::new(
                    ERR_UNSUPPORTED_SAMPLE_RATE,
                    format!(
                        "Unsupported WAV sample rate {sample_rate} Hz (expected {CONVOLUTION_SAMPLE_RATE} Hz)"
                    ),
                ));
            }

            let effective_tag = if format_tag == WAVE_FORMAT_EXTENSIBLE {
                if payload.len() < 40 {
                    return Err(ConvolutionError::new(
                        ERR_INVALID_WAV,
                        "WAVEFORMATEXTENSIBLE fmt chunk too short",
                    ));
                }
                let subformat: [u8; 16] = payload[24..40].try_into().unwrap();
                if subformat == KSDATAFORMAT_SUBTYPE_PCM {
                    WAVE_FORMAT_PCM
                } else if subformat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT {
                    WAVE_FORMAT_IEEE_FLOAT
                } else {
                    return Err(ConvolutionError::new(
                        ERR_UNSUPPORTED_FORMAT,
                        "Unsupported WAVEFORMATEXTENSIBLE subformat",
                    ));
                }
            } else {
                format_tag
            };

            let sample_format = match (effective_tag, bits_per_sample) {
                (WAVE_FORMAT_PCM, 16) => SampleFormat::Pcm16,
                (WAVE_FORMAT_PCM, 24) => SampleFormat::Pcm24,
                (WAVE_FORMAT_PCM, 32) => SampleFormat::Pcm32,
                (WAVE_FORMAT_IEEE_FLOAT, 32) => SampleFormat::Float32,
                _ => {
                    return Err(ConvolutionError::new(
                        ERR_UNSUPPORTED_FORMAT,
                        format!(
                            "Unsupported WAV format tag {effective_tag} with {bits_per_sample}-bit samples (supported: 16/24/32-bit PCM, 32-bit IEEE float)"
                        ),
                    ));
                }
            };

            let bytes_per_sample = (bits_per_sample as usize) / 8;
            if block_align != channels * bytes_per_sample {
                return Err(ConvolutionError::new(
                    ERR_INVALID_WAV,
                    "WAV block_align does not match channels * bytes_per_sample",
                ));
            }

            fmt_channels = Some(channels);
            fmt_sample_rate = Some(sample_rate);
            fmt_sample_format = Some(sample_format);
            fmt_block_align = Some(block_align);
        } else if chunk_id == b"data" {
            data_slice = Some(payload);
        }

        // RIFF chunks are word-aligned (padded to even byte count).
        pos = payload_end + (chunk_size & 1);
    }

    let channels = fmt_channels.ok_or_else(|| {
        ConvolutionError::new(ERR_INVALID_WAV, "WAV file is missing required fmt chunk")
    })?;
    let sample_rate = fmt_sample_rate.unwrap();
    let sample_format = fmt_sample_format.unwrap();
    let block_align = fmt_block_align.unwrap();
    let data = data_slice.ok_or_else(|| {
        ConvolutionError::new(ERR_INVALID_WAV, "WAV file is missing required data chunk")
    })?;

    if data.is_empty() || !data.len().is_multiple_of(block_align) {
        return Err(ConvolutionError::new(
            ERR_INVALID_WAV,
            "WAV data chunk size is empty or not a multiple of frame size",
        ));
    }

    let taps = data.len() / block_align;
    if taps == 0 || taps > MAX_CONVOLUTION_TAPS {
        return Err(ConvolutionError::new(
            ERR_INVALID_TAP_COUNT,
            format!("WAV impulse length {taps} taps is out of range (1..={MAX_CONVOLUTION_TAPS})"),
        ));
    }

    let mut planar = vec![Vec::with_capacity(taps); channels];
    let bytes_per_sample = block_align / channels;

    for frame in data.chunks_exact(block_align) {
        for (ch, dst) in planar.iter_mut().enumerate() {
            let off = ch * bytes_per_sample;
            let sample = match sample_format {
                SampleFormat::Pcm16 => {
                    let v = i16::from_le_bytes([frame[off], frame[off + 1]]);
                    v as f32 / 32768.0
                }
                SampleFormat::Pcm24 => {
                    let b0 = frame[off] as u32;
                    let b1 = (frame[off + 1] as u32) << 8;
                    let b2 = (frame[off + 2] as u32) << 16;
                    let raw = b0 | b1 | b2;
                    let signed = if (raw & 0x0080_0000) != 0 {
                        (raw | 0xFF00_0000) as i32
                    } else {
                        raw as i32
                    };
                    signed as f32 / 8_388_608.0
                }
                SampleFormat::Pcm32 => {
                    let v = i32::from_le_bytes([
                        frame[off],
                        frame[off + 1],
                        frame[off + 2],
                        frame[off + 3],
                    ]);
                    (v as f64 / 2_147_483_648.0) as f32
                }
                SampleFormat::Float32 => {
                    f32::from_le_bytes([frame[off], frame[off + 1], frame[off + 2], frame[off + 3]])
                }
            };
            if !sample.is_finite() {
                return Err(ConvolutionError::new(
                    ERR_NON_FINITE_SAMPLE,
                    format!("Non-finite sample detected in WAV channel {ch}"),
                ));
            }
            dst.push(sample);
        }
    }

    Ok(WavImpulse {
        sample_rate,
        channels: planar,
        taps,
    })
}

/// Reads and validates a 48 kHz WAV impulse response from disk on the control thread.
pub fn load_wav_file(path: &Path) -> Result<WavImpulse, ConvolutionError> {
    let bytes = std::fs::read(path).map_err(|e| {
        ConvolutionError::new(
            ERR_FILE_IO,
            format!("Failed to read WAV file '{}': {e}", path.display()),
        )
    })?;
    parse_wav_bytes(&bytes)
}

/// Per-channel zero-latency partitioned FFT convolver state.
struct ChannelConvolver {
    active: bool,
    taps: usize,
    /// Direct time-domain head taps `h[0..head_len]` where `head_len <= PART_SIZE`.
    head_taps: [f32; PART_SIZE],
    head_len: usize,
    /// Circular time-domain input history for direct head convolution.
    head_ring: [f32; PART_SIZE],
    head_pos: usize,
    /// Frequency-domain filter partitions `H[1..=num_fft_parts]`, stored as half-spectra
    /// of length `HALF_BINS` (`num_fft_parts * HALF_BINS` elements).
    num_fft_parts: usize,
    part_spectra: Vec<Complex32>,
    /// Frequency-domain delay line (FDL): `num_fft_parts` slots of `HALF_BINS`.
    fdl: Vec<Complex32>,
    fdl_pos: usize,
    /// Previous and current `PART_SIZE` input blocks for overlap-save FFT.
    prev_block: [f32; PART_SIZE],
    curr_block: [f32; PART_SIZE],
    block_pos: usize,
    /// Pre-computed tail contribution from partitions `1..=num_fft_parts` for the current block.
    fft_tail_out: [f32; PART_SIZE],
}

impl ChannelConvolver {
    fn bypass() -> Self {
        Self {
            active: false,
            taps: 0,
            head_taps: [0.0; PART_SIZE],
            head_len: 0,
            head_ring: [0.0; PART_SIZE],
            head_pos: 0,
            num_fft_parts: 0,
            part_spectra: Vec::new(),
            fdl: Vec::new(),
            fdl_pos: 0,
            prev_block: [0.0; PART_SIZE],
            curr_block: [0.0; PART_SIZE],
            block_pos: 0,
            fft_tail_out: [0.0; PART_SIZE],
        }
    }

    fn from_impulse(
        ir: &[f32],
        gain_linear: f64,
        fft: &dyn Fft<f32>,
        scratch: &mut [Complex32],
    ) -> Result<Self, ConvolutionError> {
        if ir.is_empty() || ir.len() > MAX_CONVOLUTION_TAPS {
            return Err(ConvolutionError::new(
                ERR_INVALID_TAP_COUNT,
                format!(
                    "Impulse length {} taps out of range (1..={MAX_CONVOLUTION_TAPS})",
                    ir.len()
                ),
            ));
        }
        let mut l1 = 0.0_f64;
        for &s in ir {
            if !s.is_finite() {
                return Err(ConvolutionError::new(
                    ERR_NON_FINITE_SAMPLE,
                    "Non-finite impulse response sample",
                ));
            }
            l1 += (s as f64 * gain_linear).abs();
        }
        if !l1.is_finite() || l1 > MAX_CONVOLUTION_L1_NORM {
            return Err(ConvolutionError::new(
                ERR_EXCESSIVE_GAIN,
                format!(
                    "Impulse response L1 gain norm {l1:.3} exceeds safety bound {MAX_CONVOLUTION_L1_NORM}"
                ),
            ));
        }

        let taps = ir.len();
        let head_len = taps.min(PART_SIZE);
        let mut head_taps = [0.0_f32; PART_SIZE];
        for (dst, &src) in head_taps[..head_len].iter_mut().zip(&ir[..head_len]) {
            *dst = (src as f64 * gain_linear) as f32;
        }

        let tail_taps = taps.saturating_sub(PART_SIZE);
        let num_fft_parts = tail_taps.div_ceil(PART_SIZE);
        let mut part_spectra = vec![Complex32::default(); num_fft_parts * HALF_BINS];
        let mut fft_buf = [Complex32::default(); FFT_SIZE];

        for p in 0..num_fft_parts {
            fft_buf.fill(Complex32::default());
            let start = (p + 1) * PART_SIZE;
            let end = (start + PART_SIZE).min(taps);
            for (i, &src) in ir[start..end].iter().enumerate() {
                fft_buf[i].re = (src as f64 * gain_linear) as f32;
            }
            fft.process_with_scratch(&mut fft_buf, scratch);
            part_spectra[p * HALF_BINS..(p + 1) * HALF_BINS].copy_from_slice(&fft_buf[..HALF_BINS]);
        }

        Ok(Self {
            active: true,
            taps,
            head_taps,
            head_len,
            head_ring: [0.0; PART_SIZE],
            head_pos: 0,
            num_fft_parts,
            part_spectra,
            fdl: vec![Complex32::default(); num_fft_parts * HALF_BINS],
            fdl_pos: 0,
            prev_block: [0.0; PART_SIZE],
            curr_block: [0.0; PART_SIZE],
            block_pos: 0,
            fft_tail_out: [0.0; PART_SIZE],
        })
    }

    #[inline]
    fn reset(&mut self) {
        self.head_ring.fill(0.0);
        self.head_pos = 0;
        self.fdl.fill(Complex32::default());
        self.fdl_pos = 0;
        self.prev_block.fill(0.0);
        self.curr_block.fill(0.0);
        self.block_pos = 0;
        self.fft_tail_out.fill(0.0);
    }

    #[inline]
    fn process_sample(
        &mut self,
        input: f32,
        fft: &dyn Fft<f32>,
        ifft: &dyn Fft<f32>,
        fft_buf: &mut [Complex32; FFT_SIZE],
        accum: &mut [Complex32; HALF_BINS],
        scratch: &mut [Complex32],
    ) -> f32 {
        if !self.active {
            return input;
        }

        // 1. Direct time-domain convolution for partition 0 (h[0..head_len]).
        self.head_ring[self.head_pos] = input;
        let mut sum = 0.0_f32;
        let pos = self.head_pos;
        let first_len = (pos + 1).min(self.head_len);
        // Contiguous descending slice: head_ring[pos], head_ring[pos-1], ...
        let taps_a = &self.head_taps[..first_len];
        for (k, &h) in taps_a.iter().enumerate() {
            sum += h * self.head_ring[pos - k];
        }
        if self.head_len > first_len {
            let rem = self.head_len - first_len;
            let taps_b = &self.head_taps[first_len..self.head_len];
            for (k, &h) in taps_b.iter().enumerate() {
                sum += h * self.head_ring[PART_SIZE - 1 - k];
            }
            let _ = rem;
        }
        self.head_pos = (pos + 1) & (PART_SIZE - 1);

        if self.num_fft_parts == 0 {
            return sum;
        }

        // 2. Add pre-computed FFT tail contribution for this sample.
        let out = sum + self.fft_tail_out[self.block_pos];

        // 3. Collect input for next overlap-save FFT partition boundary.
        self.curr_block[self.block_pos] = input;
        self.block_pos += 1;

        if self.block_pos == PART_SIZE {
            self.block_pos = 0;
            self.advance_fft_block(fft, ifft, fft_buf, accum, scratch);
        }

        out
    }

    #[inline]
    fn advance_fft_block(
        &mut self,
        fft: &dyn Fft<f32>,
        ifft: &dyn Fft<f32>,
        fft_buf: &mut [Complex32; FFT_SIZE],
        accum: &mut [Complex32; HALF_BINS],
        scratch: &mut [Complex32],
    ) {
        // Construct overlap-save input: [prev_block | curr_block]
        for i in 0..PART_SIZE {
            fft_buf[i] = Complex32::new(self.prev_block[i], 0.0);
            fft_buf[PART_SIZE + i] = Complex32::new(self.curr_block[i], 0.0);
        }
        self.prev_block.copy_from_slice(&self.curr_block);

        // Forward FFT and store half-spectrum in FDL at current slot.
        fft.process_with_scratch(fft_buf, scratch);
        let fdl_slot = self.fdl_pos * HALF_BINS;
        self.fdl[fdl_slot..fdl_slot + HALF_BINS].copy_from_slice(&fft_buf[..HALF_BINS]);

        // Multiply-accumulate across all FFT partitions in the half-spectrum.
        accum.fill(Complex32::default());
        let num_parts = self.num_fft_parts;
        let mut slot = self.fdl_pos;
        for p in 0..num_parts {
            let x_slice = &self.fdl[slot * HALF_BINS..(slot + 1) * HALF_BINS];
            let h_slice = &self.part_spectra[p * HALF_BINS..(p + 1) * HALF_BINS];
            for k in 0..HALF_BINS {
                let x = x_slice[k];
                let h = h_slice[k];
                accum[k].re += x.re * h.re - x.im * h.im;
                accum[k].im += x.re * h.im + x.im * h.re;
            }
            if slot == 0 {
                slot = num_parts - 1;
            } else {
                slot -= 1;
            }
        }
        self.fdl_pos += 1;
        if self.fdl_pos == num_parts {
            self.fdl_pos = 0;
        }

        // Reconstruct full conjugate-symmetric spectrum for complex IFFT.
        fft_buf[..HALF_BINS].copy_from_slice(accum);
        for k in 1..PART_SIZE {
            fft_buf[FFT_SIZE - k] = accum[k].conj();
        }
        ifft.process_with_scratch(fft_buf, scratch);

        // Save second half [PART_SIZE..FFT_SIZE], scaled by 1 / FFT_SIZE.
        const INV_N: f32 = 1.0 / (FFT_SIZE as f32);
        for i in 0..PART_SIZE {
            self.fft_tail_out[i] = fft_buf[PART_SIZE + i].re * INV_N;
        }
    }
}

/// Deterministic 128-bit content hasher computed on the control thread so the audio thread
/// can detect unchanged impulse responses in O(1) without scanning FFT spectra.
struct ImpulseHasher {
    h1: u64,
    h2: u64,
}

impl ImpulseHasher {
    fn new() -> Self {
        Self {
            h1: 0xcbf2_9ce4_8422_2325,
            h2: 0x1000_0000_01b3_55aa,
        }
    }

    #[inline]
    fn write_u64(&mut self, v: u64) {
        self.h1 ^= v;
        self.h1 = self.h1.wrapping_mul(0x0100_0000_01b3);
        self.h2 ^= v.wrapping_add(0x9e37_79b9_7f4a_7c15);
        self.h2 = self.h2.rotate_left(27).wrapping_mul(0x94d0_49bb_1331_11eb);
    }

    #[inline]
    fn write_u32(&mut self, v: u32) {
        self.write_u64(v as u64);
    }

    fn finish(mut self) -> [u64; 2] {
        self.h1 ^= self.h1 >> 33;
        self.h1 = self.h1.wrapping_mul(0xff51_afd7_ed55_8ccd);
        self.h1 ^= self.h1 >> 33;
        self.h2 ^= self.h2 >> 30;
        self.h2 = self.h2.wrapping_mul(0xbf58_476d_1ce4_e5b9);
        self.h2 ^= self.h2 >> 27;
        [self.h1, self.h2]
    }
}

/// Complete multichannel partitioned FFT convolver bank, constructed on the control thread.
pub struct ConvolverBank {
    channels: Vec<ChannelConvolver>,
    fft: std::sync::Arc<dyn Fft<f32>>,
    ifft: std::sync::Arc<dyn Fft<f32>>,
    fft_buf: Box<[Complex32; FFT_SIZE]>,
    accum: Box<[Complex32; HALF_BINS]>,
    scratch: Vec<Complex32>,
    enabled: bool,
    max_taps: usize,
    fingerprint: [u64; 2],
}

impl ConvolverBank {
    /// Builds a multichannel convolver bank from pre-decoded impulse slices (control thread).
    /// Each entry in `impulses` corresponds to one output channel (`None` = pass-through).
    pub fn from_impulses(
        impulses: &[Option<&[f32]>],
        enabled: bool,
        gain_db: f64,
    ) -> Result<Self, ConvolutionError> {
        if impulses.is_empty() || impulses.len() > MAX_CONVOLUTION_CHANNELS {
            return Err(ConvolutionError::new(
                ERR_CHANNEL_MISMATCH,
                format!("Invalid convolution channel count: {}", impulses.len()),
            ));
        }
        if !gain_db.is_finite()
            || !(MIN_CONVOLUTION_GAIN_DB..=MAX_CONVOLUTION_GAIN_DB).contains(&gain_db)
        {
            return Err(ConvolutionError::new(
                ERR_INVALID_ARG,
                format!(
                    "Convolution gain {gain_db} dB out of range ({MIN_CONVOLUTION_GAIN_DB}..={MAX_CONVOLUTION_GAIN_DB})"
                ),
            ));
        }
        let gain_linear = 10.0_f64.powf(gain_db / 20.0);
        let mut planner = FftPlanner::<f32>::new();
        let fft = planner.plan_fft_forward(FFT_SIZE);
        let ifft = planner.plan_fft_inverse(FFT_SIZE);
        let scratch_len = fft
            .get_inplace_scratch_len()
            .max(ifft.get_inplace_scratch_len());
        let mut scratch = vec![Complex32::default(); scratch_len];

        let mut hasher = ImpulseHasher::new();
        hasher.write_u64(impulses.len() as u64);

        let mut channels = Vec::with_capacity(impulses.len());
        let mut max_taps = 0usize;
        for maybe_ir in impulses {
            match maybe_ir {
                Some(ir) => {
                    let ch = ChannelConvolver::from_impulse(
                        ir,
                        gain_linear,
                        fft.as_ref(),
                        &mut scratch,
                    )?;
                    hasher.write_u32(1);
                    hasher.write_u64(ir.len() as u64);
                    for &s in *ir {
                        let scaled = (s as f64 * gain_linear) as f32;
                        let bits = if scaled == 0.0 { 0 } else { scaled.to_bits() };
                        hasher.write_u32(bits);
                    }
                    max_taps = max_taps.max(ch.taps);
                    channels.push(ch);
                }
                None => {
                    hasher.write_u32(0);
                    channels.push(ChannelConvolver::bypass());
                }
            }
        }

        let effective_enabled = enabled && max_taps > 0;
        hasher.write_u32(u32::from(effective_enabled));
        let fingerprint = hasher.finish();

        Ok(Self {
            channels,
            fft,
            ifft,
            fft_buf: Box::new([Complex32::default(); FFT_SIZE]),
            accum: Box::new([Complex32::default(); HALF_BINS]),
            scratch,
            enabled: effective_enabled,
            max_taps,
            fingerprint,
        })
    }

    /// Loads and validates a multichannel convolver bank from disk WAV files (control thread).
    ///
    /// - `global_file`: optional mono (applied to all channels) or `channel_count`-channel WAV
    ///   (mapped in renderer-standard order).
    /// - `channel_files`: optional per-channel mono WAV overrides; length must be `<= channel_count`.
    pub fn from_files(
        channel_count: usize,
        enabled: bool,
        gain_db: f64,
        global_file: Option<&Path>,
        channel_files: &[Option<&Path>],
    ) -> Result<Self, ConvolutionError> {
        if channel_count == 0 || channel_count > MAX_CONVOLUTION_CHANNELS {
            return Err(ConvolutionError::new(
                ERR_CHANNEL_MISMATCH,
                format!("Invalid output channel count: {channel_count}"),
            ));
        }
        if channel_files.len() > channel_count {
            return Err(ConvolutionError::new(
                ERR_CHANNEL_MISMATCH,
                format!(
                    "Per-channel WAV list length {} exceeds output channel count {channel_count}",
                    channel_files.len()
                ),
            ));
        }
        if !gain_db.is_finite()
            || !(MIN_CONVOLUTION_GAIN_DB..=MAX_CONVOLUTION_GAIN_DB).contains(&gain_db)
        {
            return Err(ConvolutionError::new(
                ERR_INVALID_ARG,
                format!(
                    "Convolution gain {gain_db} dB out of range ({MIN_CONVOLUTION_GAIN_DB}..={MAX_CONVOLUTION_GAIN_DB})"
                ),
            ));
        }

        let global_wav = match global_file {
            Some(path) => {
                let wav = load_wav_file(path)?;
                if wav.channels.len() != 1 && wav.channels.len() != channel_count {
                    return Err(ConvolutionError::new(
                        ERR_CHANNEL_MISMATCH,
                        format!(
                            "Global WAV '{}' has {} channels, expected 1 (mono) or {channel_count}",
                            path.display(),
                            wav.channels.len()
                        ),
                    ));
                }
                Some(wav)
            }
            None => None,
        };

        let mut per_channel_wavs: Vec<Option<WavImpulse>> = Vec::with_capacity(channel_count);
        for ch in 0..channel_count {
            let maybe_path = channel_files.get(ch).copied().flatten();
            if let Some(path) = maybe_path {
                let wav = load_wav_file(path)?;
                if wav.channels.len() != 1 {
                    return Err(ConvolutionError::new(
                        ERR_CHANNEL_MISMATCH,
                        format!(
                            "Per-channel WAV '{}' for channel {ch} has {} channels, expected 1 (mono)",
                            path.display(),
                            wav.channels.len()
                        ),
                    ));
                }
                per_channel_wavs.push(Some(wav));
            } else {
                per_channel_wavs.push(None);
            }
        }

        let mut impulse_refs: Vec<Option<&[f32]>> = Vec::with_capacity(channel_count);
        for (ch, ch_wav) in per_channel_wavs.iter().enumerate() {
            if let Some(wav) = ch_wav {
                impulse_refs.push(Some(&wav.channels[0]));
            } else if let Some(gwav) = &global_wav {
                if gwav.channels.len() == 1 {
                    impulse_refs.push(Some(&gwav.channels[0]));
                } else {
                    impulse_refs.push(Some(&gwav.channels[ch]));
                }
            } else {
                impulse_refs.push(None);
            }
        }

        Self::from_impulses(&impulse_refs, enabled, gain_db)
    }

    #[inline]
    pub fn channels(&self) -> usize {
        self.channels.len()
    }

    #[inline]
    pub fn enabled(&self) -> bool {
        self.enabled
    }

    #[inline]
    pub fn max_taps(&self) -> usize {
        self.max_taps
    }

    #[inline]
    pub fn fingerprint(&self) -> [u64; 2] {
        self.fingerprint
    }

    #[inline]
    pub fn tail_frames(&self) -> u32 {
        if self.enabled && self.max_taps > 1 {
            (self.max_taps - 1) as u32
        } else {
            0
        }
    }

    #[inline]
    pub fn reset(&mut self) {
        for ch in &mut self.channels {
            ch.reset();
        }
    }

    /// Processes a single sample for channel `ch` with zero heap allocations and zero locks.
    #[inline]
    pub fn process_sample(&mut self, ch: usize, input: f32) -> f32 {
        self.channels[ch].process_sample(
            input,
            self.fft.as_ref(),
            self.ifft.as_ref(),
            &mut self.fft_buf,
            &mut self.accum,
            &mut self.scratch,
        )
    }
}

/// Sentinel pointer indicating "disable/clear convolution" without allocating.
const CLEAR_SENTINEL: usize = 1;

/// Wait-free handoff of `ConvolverBank` from control thread to audio thread.
///
/// The audio thread NEVER allocates and NEVER drops a `ConvolverBank`.
/// When the audio thread replaces its active bank, it parks the previous pointer in
/// `retired` (or a small wait-free retire array), and the control thread reclaims
/// and drops retired banks on subsequent publishes or on `Drop`.
pub struct ConvolutionLiveControl {
    channels: usize,
    pending: AtomicPtr<ConvolverBank>,
    retired: [AtomicPtr<ConvolverBank>; 8],
    publish_lock: Mutex<()>,
}

// SAFETY: Ownership of each `Box<ConvolverBank>` is transferred atomically via `swap`,
// so at most one thread accesses any given `ConvolverBank` at any instant.
unsafe impl Send for ConvolutionLiveControl {}
unsafe impl Sync for ConvolutionLiveControl {}

impl ConvolutionLiveControl {
    pub fn new(channels: usize) -> Self {
        Self {
            channels,
            pending: AtomicPtr::new(std::ptr::null_mut()),
            retired: std::array::from_fn(|_| AtomicPtr::new(std::ptr::null_mut())),
            publish_lock: Mutex::new(()),
        }
    }

    /// Control thread only: reclaims any retired banks previously parked by the audio thread.
    pub fn reclaim_retired(&self) {
        for slot in &self.retired {
            let ptr = slot.swap(std::ptr::null_mut(), Ordering::AcqRel);
            if !ptr.is_null() {
                // SAFETY: `ptr` was created via `Box::into_raw` and retired by the audio thread.
                unsafe {
                    drop(Box::from_raw(ptr));
                }
            }
        }
    }

    /// Control thread only: publishes a new `ConvolverBank` (or `None` to disable) to the audio thread.
    pub fn publish(&self, bank: Option<Box<ConvolverBank>>) -> Result<(), ConvolutionError> {
        if let Some(ref b) = bank
            && b.channels() != self.channels
        {
            return Err(ConvolutionError::new(
                ERR_CHANNEL_MISMATCH,
                format!(
                    "Convolution bank channel count {} does not match pipeline {}",
                    b.channels(),
                    self.channels
                ),
            ));
        }
        let _guard = self.publish_lock.lock().unwrap_or_else(|e| e.into_inner());
        self.reclaim_retired();
        let next_ptr = match bank {
            Some(b) => Box::into_raw(b),
            None => CLEAR_SENTINEL as *mut ConvolverBank,
        };
        let prev = self.pending.swap(next_ptr, Ordering::AcqRel);
        if !prev.is_null() && prev as usize != CLEAR_SENTINEL {
            // SAFETY: Unconsumed bank replaced before audio thread polled it; safe to drop on control thread.
            unsafe {
                drop(Box::from_raw(prev));
            }
        }
        Ok(())
    }

    /// Audio thread only (wait-free, zero allocations, zero drops):
    /// Polls for a pending bank update. Returns `Some(Option<Box<ConvolverBank>>)` if updated.
    #[inline]
    pub fn poll(&self) -> Option<Option<Box<ConvolverBank>>> {
        if self.pending.load(Ordering::Acquire).is_null() {
            return None;
        }
        let ptr = self.pending.swap(std::ptr::null_mut(), Ordering::AcqRel);
        if ptr.is_null() {
            return None;
        }
        if ptr as usize == CLEAR_SENTINEL {
            Some(None)
        } else {
            // SAFETY: `ptr` was produced by `Box::into_raw` on the control thread.
            Some(Some(unsafe { Box::from_raw(ptr) }))
        }
    }

    /// Audio thread only (wait-free, zero drops): hands an old `Box<ConvolverBank>` back to
    /// the control thread for deferred deallocation.
    #[inline]
    pub fn retire(&self, bank: Box<ConvolverBank>) {
        let raw = Box::into_raw(bank);
        for slot in &self.retired {
            if slot
                .compare_exchange(
                    std::ptr::null_mut(),
                    raw,
                    Ordering::AcqRel,
                    Ordering::Relaxed,
                )
                .is_ok()
            {
                return;
            }
        }
        // Fallback only if 8 live swaps happened without a single control-thread reclaim.
        let prev = self.retired[0].swap(raw, Ordering::AcqRel);
        if !prev.is_null() {
            // Extremely unlikely; leak rather than ever freeing on the audio thread.
            let _ = prev;
        }
    }
}

impl Drop for ConvolutionLiveControl {
    fn drop(&mut self) {
        let ptr = self.pending.swap(std::ptr::null_mut(), Ordering::AcqRel);
        if !ptr.is_null() && ptr as usize != CLEAR_SENTINEL {
            unsafe {
                drop(Box::from_raw(ptr));
            }
        }
        self.reclaim_retired();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Helper to encode a WAV byte buffer for tests.
    fn encode_wav(
        sample_rate: u32,
        channels: &[Vec<f32>],
        format_tag: u16,
        bits_per_sample: u16,
        extensible: bool,
    ) -> Vec<u8> {
        let num_channels = channels.len() as u16;
        let frames = channels[0].len();
        let bytes_per_sample = (bits_per_sample / 8) as usize;
        let block_align = (num_channels as usize) * bytes_per_sample;
        let byte_rate = sample_rate * (block_align as u32);
        let data_size = frames * block_align;
        let fmt_size: u32 = if extensible { 40 } else { 16 };
        let riff_size: u32 = 4 + (8 + fmt_size) + (8 + data_size as u32);

        let mut out = Vec::with_capacity((riff_size + 8) as usize);
        out.extend_from_slice(b"RIFF");
        out.extend_from_slice(&riff_size.to_le_bytes());
        out.extend_from_slice(b"WAVE");

        out.extend_from_slice(b"fmt ");
        out.extend_from_slice(&fmt_size.to_le_bytes());
        let tag = if extensible {
            WAVE_FORMAT_EXTENSIBLE
        } else {
            format_tag
        };
        out.extend_from_slice(&tag.to_le_bytes());
        out.extend_from_slice(&num_channels.to_le_bytes());
        out.extend_from_slice(&sample_rate.to_le_bytes());
        out.extend_from_slice(&byte_rate.to_le_bytes());
        out.extend_from_slice(&(block_align as u16).to_le_bytes());
        out.extend_from_slice(&bits_per_sample.to_le_bytes());
        if extensible {
            out.extend_from_slice(&22u16.to_le_bytes()); // cbSize
            out.extend_from_slice(&bits_per_sample.to_le_bytes()); // validBitsPerSample
            out.extend_from_slice(&0u32.to_le_bytes()); // channelMask
            let subformat = if format_tag == WAVE_FORMAT_IEEE_FLOAT {
                KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
            } else {
                KSDATAFORMAT_SUBTYPE_PCM
            };
            out.extend_from_slice(&subformat);
        }

        out.extend_from_slice(b"data");
        out.extend_from_slice(&(data_size as u32).to_le_bytes());
        for f in 0..frames {
            for ch in channels {
                let s = ch[f];
                match (format_tag, bits_per_sample) {
                    (WAVE_FORMAT_PCM, 16) => {
                        let v = (s * 32768.0).round().clamp(-32768.0, 32767.0) as i16;
                        out.extend_from_slice(&v.to_le_bytes());
                    }
                    (WAVE_FORMAT_PCM, 24) => {
                        let v = (s * 8_388_608.0).round().clamp(-8_388_608.0, 8_388_607.0) as i32;
                        let b = v.to_le_bytes();
                        out.extend_from_slice(&b[0..3]);
                    }
                    (WAVE_FORMAT_PCM, 32) => {
                        let v = (s as f64 * 2_147_483_648.0)
                            .round()
                            .clamp(-2_147_483_648.0, 2_147_483_647.0)
                            as i32;
                        out.extend_from_slice(&v.to_le_bytes());
                    }
                    (WAVE_FORMAT_IEEE_FLOAT, 32) => {
                        out.extend_from_slice(&s.to_le_bytes());
                    }
                    _ => unreachable!(),
                }
            }
        }
        out
    }

    fn reference_convolve(x: &[f32], h: &[f32]) -> Vec<f32> {
        let mut y = vec![0.0_f64; x.len() + h.len() - 1];
        for (i, &xi) in x.iter().enumerate() {
            for (k, &hk) in h.iter().enumerate() {
                y[i + k] += xi as f64 * hk as f64;
            }
        }
        y.into_iter().map(|v| v as f32).collect()
    }

    #[test]
    fn wav_parser_supports_16_24_32_pcm_and_32_float_and_extensible() {
        let ir = vec![
            vec![0.5_f32, -0.25, 0.125, 0.0],
            vec![-0.5, 0.25, -0.125, 0.0],
        ];
        for (tag, bits, ext, tol) in [
            (WAVE_FORMAT_PCM, 16, false, 1e-4_f32),
            (WAVE_FORMAT_PCM, 24, false, 1e-6_f32),
            (WAVE_FORMAT_PCM, 32, false, 1e-7_f32),
            (WAVE_FORMAT_IEEE_FLOAT, 32, false, 1e-7_f32),
            (WAVE_FORMAT_PCM, 24, true, 1e-6_f32),
            (WAVE_FORMAT_IEEE_FLOAT, 32, true, 1e-7_f32),
        ] {
            let bytes = encode_wav(48_000, &ir, tag, bits, ext);
            let parsed = parse_wav_bytes(&bytes).expect("valid WAV should parse");
            assert_eq!(parsed.sample_rate, 48_000);
            assert_eq!(parsed.channels.len(), 2);
            assert_eq!(parsed.taps, 4);
            for c in 0..2 {
                for t in 0..4 {
                    assert!(
                        (parsed.channels[c][t] - ir[c][t]).abs() <= tol,
                        "mismatch for tag={tag} bits={bits} ext={ext}"
                    );
                }
            }
        }
    }

    #[test]
    fn wav_parser_rejects_invalid_sample_rate_bit_depth_nan_and_taps() {
        let ir = vec![vec![0.5_f32, 0.25]];
        // Wrong sample rate (44.1 kHz)
        let sr_err = parse_wav_bytes(&encode_wav(44_100, &ir, WAVE_FORMAT_IEEE_FLOAT, 32, false))
            .unwrap_err();
        assert_eq!(sr_err.code, ERR_UNSUPPORTED_SAMPLE_RATE);

        // Non-finite sample (NaN)
        let nan_ir = vec![vec![0.5_f32, f32::NAN]];
        let nan_err = parse_wav_bytes(&encode_wav(
            48_000,
            &nan_ir,
            WAVE_FORMAT_IEEE_FLOAT,
            32,
            false,
        ))
        .unwrap_err();
        assert_eq!(nan_err.code, ERR_NON_FINITE_SAMPLE);

        // Non-finite sample (Inf)
        let inf_ir = vec![vec![f32::INFINITY, 0.0]];
        let inf_err = parse_wav_bytes(&encode_wav(
            48_000,
            &inf_ir,
            WAVE_FORMAT_IEEE_FLOAT,
            32,
            false,
        ))
        .unwrap_err();
        assert_eq!(inf_err.code, ERR_NON_FINITE_SAMPLE);

        // Unsupported bit depth (8-bit PCM)
        let mut bad_bits = encode_wav(48_000, &ir, WAVE_FORMAT_PCM, 16, false);
        // Overwrite bits_per_sample at offset 34..36 to 8 and block_align at 32..34 to 1
        bad_bits[32..34].copy_from_slice(&1u16.to_le_bytes());
        bad_bits[34..36].copy_from_slice(&8u16.to_le_bytes());
        let bits_err = parse_wav_bytes(&bad_bits).unwrap_err();
        assert_eq!(bits_err.code, ERR_UNSUPPORTED_FORMAT);

        // Too many taps (> 65536)
        let too_long = vec![vec![0.0_f32; MAX_CONVOLUTION_TAPS + 1]];
        let tap_err = parse_wav_bytes(&encode_wav(
            48_000,
            &too_long,
            WAVE_FORMAT_IEEE_FLOAT,
            32,
            false,
        ))
        .unwrap_err();
        assert_eq!(tap_err.code, ERR_INVALID_TAP_COUNT);

        // Excessive L1 gain
        let loud = vec![1.0_f32; 64];
        let gain_err = ConvolverBank::from_impulses(&[Some(&loud)], true, 0.0)
            .err()
            .expect("excessive L1 gain must fail");
        assert_eq!(gain_err.code, ERR_EXCESSIVE_GAIN);
    }

    #[test]
    fn multichannel_714_convolver_matches_reference_within_1e5_across_block_boundaries_and_drain() {
        // 12-channel (7.1.4) synthetic impulse responses spanning multiple FFT partitions (1100 taps).
        let num_channels = 12;
        let taps = 1100;
        let mut irs = Vec::with_capacity(num_channels);
        for ch in 0..num_channels {
            let mut h = vec![0.0_f32; taps];
            // Distinct damped multi-echo room response per channel
            let decay = 0.996_f32 - (ch as f32) * 0.0002;
            let mut env = 0.5_f32;
            for (t, dst) in h.iter_mut().enumerate() {
                if t == 0 {
                    *dst = 0.6;
                } else if t == 17 + ch * 3
                    || t == 255
                    || t == 256
                    || t == 512 + ch * 11
                    || t == 1099
                {
                    *dst = env * if (t + ch) % 2 == 0 { 0.12 } else { -0.11 };
                } else if t % (31 + ch) == 0 {
                    *dst = env * 0.02 * ((t as f32 * 0.13).sin());
                }
                env *= decay;
            }
            irs.push(h);
        }

        // Write 12-channel 48 kHz 32-bit float WAV to temp file and load via `from_files`.
        let wav_path =
            std::env::temp_dir().join(format!("nsp_conv_714_test_{}.wav", std::process::id()));
        std::fs::write(
            &wav_path,
            encode_wav(48_000, &irs, WAVE_FORMAT_IEEE_FLOAT, 32, false),
        )
        .unwrap();

        let mut bank = ConvolverBank::from_files(num_channels, true, 0.0, Some(&wav_path), &[])
            .expect("12-ch WAV should load");
        let _ = std::fs::remove_file(&wav_path);
        assert_eq!(bank.max_taps(), taps);
        assert_eq!(bank.tail_frames(), (taps - 1) as u32);

        // Generate 1,500 frames of distinct deterministic signals per channel.
        let signal_frames = 1500;
        let mut inputs = vec![vec![0.0_f32; signal_frames]; num_channels];
        for (ch, ch_input) in inputs.iter_mut().enumerate() {
            for (t, sample) in ch_input.iter_mut().enumerate() {
                let phase = (t as f32) * (0.05 + ch as f32 * 0.017);
                *sample = 0.4 * phase.sin() + 0.2 * (phase * 2.7).cos();
            }
        }

        // Process across irregular block sizes (37, 480, 129, 256, ...) + full drain.
        let total_frames = signal_frames + taps - 1;
        let mut outputs = vec![vec![0.0_f32; total_frames]; num_channels];
        let block_sizes = [37, 480, 129, 256, 513, 19, 300];
        let mut frame = 0usize;
        let mut blk_idx = 0usize;
        while frame < total_frames {
            let chunk = block_sizes[blk_idx % block_sizes.len()].min(total_frames - frame);
            blk_idx += 1;
            for f in frame..frame + chunk {
                for ch in 0..num_channels {
                    let x = if f < signal_frames {
                        inputs[ch][f]
                    } else {
                        0.0
                    };
                    outputs[ch][f] = bank.process_sample(ch, x);
                }
            }
            frame += chunk;
        }

        // Compare every channel and every sample (including drain tail) against time-domain reference.
        let mut max_err = 0.0_f32;
        for ch in 0..num_channels {
            let expected = reference_convolve(&inputs[ch], &irs[ch]);
            assert_eq!(expected.len(), total_frames);
            for t in 0..total_frames {
                let err = (outputs[ch][t] - expected[t]).abs();
                if err > max_err {
                    max_err = err;
                }
            }
        }
        assert!(
            max_err < 1e-5,
            "multichannel convolution max error {max_err} exceeded 1e-5"
        );
    }

    #[test]
    fn sixteen_channel_65536_tap_realtime_headroom() {
        // 16 channels × 65,536 taps at 48 kHz: verify correctness and real-time throughput.
        let num_channels = 16;
        let mut ir = vec![0.0_f32; MAX_CONVOLUTION_TAPS];
        ir[0] = 0.5;
        ir[255] = 0.1;
        ir[256] = -0.1;
        ir[32_768] = 0.05;
        ir[65_535] = -0.025;
        let refs: Vec<Option<&[f32]>> = (0..num_channels).map(|_| Some(ir.as_slice())).collect();
        let mut bank = ConvolverBank::from_impulses(&refs, true, 0.0).unwrap();
        assert_eq!(bank.max_taps(), MAX_CONVOLUTION_TAPS);
        assert_eq!(bank.tail_frames(), (MAX_CONVOLUTION_TAPS - 1) as u32);

        // Process 4,800 frames (100 ms of 16-channel 48 kHz audio = 10 × 480-frame blocks).
        let frames = 4800;
        let start = std::time::Instant::now();
        let mut impulse_at_0 = 0.0_f32;
        let mut impulse_at_256 = 0.0_f32;
        for f in 0..frames {
            let x = if f == 0 { 1.0_f32 } else { 0.0 };
            for ch in 0..num_channels {
                let y = bank.process_sample(ch, x);
                if ch == 0 && f == 0 {
                    impulse_at_0 = y;
                }
                if ch == 0 && f == 256 {
                    impulse_at_256 = y;
                }
            }
        }
        let elapsed = start.elapsed();
        assert!((impulse_at_0 - 0.5).abs() < 1e-6, "{impulse_at_0}");
        assert!((impulse_at_256 - (-0.1)).abs() < 1e-5, "{impulse_at_256}");
        // 100 ms of audio must finish well within 100 ms in opt-level=3 test builds.
        assert!(
            elapsed.as_millis() < 100,
            "16ch x 65536-tap convolution took {} ms for 100 ms audio",
            elapsed.as_millis()
        );
    }

    #[test]
    fn from_files_validates_channel_mismatch_and_missing_file() {
        let missing = Path::new("/nonexistent/path/to/missing_ir.wav");
        let err = ConvolverBank::from_files(12, true, 0.0, Some(missing), &[])
            .err()
            .unwrap();
        assert_eq!(err.code, ERR_FILE_IO);

        // Stereo WAV passed as global file for 12-channel layout -> mismatch
        let stereo_path = std::env::temp_dir().join(format!(
            "nsp_conv_stereo_mismatch_{}.wav",
            std::process::id()
        ));
        let stereo_ir = vec![vec![1.0_f32, 0.0], vec![1.0_f32, 0.0]];
        std::fs::write(
            &stereo_path,
            encode_wav(48_000, &stereo_ir, WAVE_FORMAT_IEEE_FLOAT, 32, false),
        )
        .unwrap();
        let err = ConvolverBank::from_files(12, true, 0.0, Some(&stereo_path), &[])
            .err()
            .unwrap();
        assert_eq!(err.code, ERR_CHANNEL_MISMATCH);

        // Stereo WAV passed as per-channel override -> mismatch
        let err2 = ConvolverBank::from_files(12, true, 0.0, None, &[Some(&stereo_path)])
            .err()
            .unwrap();
        assert_eq!(err2.code, ERR_CHANNEL_MISMATCH);
        let _ = std::fs::remove_file(&stereo_path);
    }
}
