// SPDX-License-Identifier: Apache-2.0

#![allow(
    clippy::collapsible_if,
    clippy::needless_range_loop,
    clippy::too_many_arguments
)]

use std::fmt;

use super::allocation::{
    AllocationState, BitAllocationParams, DeltaBitAllocationMode, DeltaBitAllocationState,
    DitherRng, LFE_END_MANTISSA, MantissaDecodeState, MantissaGroupState, grouped_exponent_count,
    sample_rate_index,
};
use super::bitstream::BitReader;
use super::imdct::ImdctState;
use super::metadata::{
    JocPayload, MetadataParseState, ParsedEmdfPayloadData, parse_emdf_payload_body_with_state,
};
use super::pcm::CorePcmFrame;
use crate::BedChannel;
use std::sync::atomic::{AtomicU8, Ordering};
use thiserror::Error;

const EAC3_BLOCKS: [u8; 4] = [1, 2, 3, 6];
const AC3_SAMPLE_RATES: [u32; 3] = [48_000, 44_100, 32_000];
const AC3_CHANNELS: [u8; 8] = [2, 1, 2, 3, 3, 4, 4, 5];
const DEF_CPL_BNDSTRC: [bool; 18] = [
    false, false, false, false, false, false, false, false, true, false, true, true, false, true,
    true, true, true, true,
];
/// Stereo rematrixing band boundaries in transform-coefficient bins
/// (A/52 Table; matches FFmpeg `ff_ac3_rematrix_band_tab`). Band `b` spans
/// `[REMATRIX_BAND_TAB[b], REMATRIX_BAND_TAB[b + 1])`.
const REMATRIX_BAND_TAB: [usize; 5] = [13, 25, 37, 61, 253];
const ECPL_SUBBAND_TAB: [usize; 23] = [
    13, 19, 25, 31, 37, 49, 61, 73, 85, 97, 109, 121, 133, 145, 157, 169, 181, 193, 205, 217, 229,
    241, 253,
];
const SPX_MAX_SUBBANDS: usize = 17;
/// Table E2.15 default spectral extension banding structure (FFmpeg
/// `ff_eac3_default_spx_band_struct`). Applied at block 0 when the band
/// structure is not transmitted; persists across the frame otherwise.
const DEF_SPX_BNDSTRC: [bool; SPX_MAX_SUBBANDS] = [
    false, false, false, false, false, false, false, false, true, false, true, false, true, false,
    true, false, true,
];
const FRM_EXP_STRATEGIES: [[u8; 6]; 32] = [
    [1, 0, 0, 0, 0, 0],
    [1, 0, 0, 0, 0, 3],
    [1, 0, 0, 0, 2, 0],
    [1, 0, 0, 0, 3, 3],
    [2, 0, 0, 2, 0, 0],
    [2, 0, 0, 2, 0, 3],
    [2, 0, 0, 3, 2, 0],
    [2, 0, 0, 3, 3, 3],
    [2, 0, 1, 0, 0, 0],
    [2, 0, 2, 0, 0, 3],
    [2, 0, 2, 0, 2, 0],
    [2, 0, 2, 0, 3, 3],
    [2, 0, 3, 2, 0, 0],
    [2, 0, 3, 2, 0, 3],
    [2, 0, 3, 3, 2, 0],
    [2, 0, 3, 3, 3, 3],
    [3, 1, 0, 0, 0, 0],
    [3, 1, 0, 0, 0, 3],
    [3, 2, 0, 0, 2, 0],
    [3, 2, 0, 0, 3, 3],
    [3, 2, 0, 2, 0, 0],
    [3, 2, 0, 2, 0, 3],
    [3, 2, 0, 3, 2, 0],
    [3, 2, 0, 3, 3, 3],
    [3, 3, 1, 0, 0, 0],
    [3, 3, 2, 0, 0, 3],
    [3, 3, 2, 0, 2, 0],
    [3, 3, 2, 0, 3, 3],
    [3, 3, 3, 2, 0, 0],
    [3, 3, 3, 2, 0, 3],
    [3, 3, 3, 3, 2, 0],
    [3, 3, 3, 3, 3, 3],
];

const LOG_LEVEL_ERROR: u8 = 1;
const LOG_LEVEL_WARN: u8 = 2;
const LOG_LEVEL_INFO: u8 = 3;
const LOG_LEVEL_DEBUG: u8 = 4;
const LOG_LEVEL_TRACE: u8 = 5;

static AUX_LOG_LEVEL: AtomicU8 = AtomicU8::new(LOG_LEVEL_DEBUG);

const fn encode_log_level(level: log::Level) -> u8 {
    match level {
        log::Level::Error => LOG_LEVEL_ERROR,
        log::Level::Warn => LOG_LEVEL_WARN,
        log::Level::Info => LOG_LEVEL_INFO,
        log::Level::Debug => LOG_LEVEL_DEBUG,
        log::Level::Trace => LOG_LEVEL_TRACE,
    }
}

const fn decode_log_level(level: u8) -> log::Level {
    match level {
        LOG_LEVEL_ERROR => log::Level::Error,
        LOG_LEVEL_WARN => log::Level::Warn,
        LOG_LEVEL_INFO => log::Level::Info,
        LOG_LEVEL_TRACE => log::Level::Trace,
        _ => log::Level::Debug,
    }
}

pub(crate) fn set_aux_log_level(level: log::Level) {
    AUX_LOG_LEVEL.store(encode_log_level(level), Ordering::Relaxed);
}

fn aux_log_level() -> log::Level {
    decode_log_level(AUX_LOG_LEVEL.load(Ordering::Relaxed))
}

fn emit_aux_debug(args: fmt::Arguments<'_>) {
    log::log!(target: "starmine_ad::eac3dec::aux", aux_log_level(), "{args}");
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
/// E-AC-3 frame coding mode.
pub enum FrameType {
    LegacyAc3,
    Independent,
    Dependent,
    Ac3Convert,
}

impl fmt::Display for FrameType {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            FrameType::LegacyAc3 => f.write_str("legacy-ac3"),
            FrameType::Independent => f.write_str("independent"),
            FrameType::Dependent => f.write_str("dependent"),
            FrameType::Ac3Convert => f.write_str("ac3-convert"),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
/// Where the EMDF payloads were recovered from for this access unit.
pub enum EmdfSource {
    None,
    AuxData,
    FrameScanFallback,
}

impl fmt::Display for EmdfSource {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            EmdfSource::None => f.write_str("none"),
            EmdfSource::AuxData => f.write_str("aux-data"),
            EmdfSource::FrameScanFallback => f.write_str("frame-scan"),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
/// Outcome of the auxiliary-data extraction path.
pub enum AuxParseStatus {
    Disabled,
    Extracted,
    SyncAnchoredRecovery,
    NoBlockStartInfo,
    UnsupportedSyntax,
    SyntaxMismatch,
}

impl fmt::Display for AuxParseStatus {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            AuxParseStatus::Disabled => f.write_str("disabled"),
            AuxParseStatus::Extracted => f.write_str("extracted"),
            AuxParseStatus::SyncAnchoredRecovery => f.write_str("sync-anchored"),
            AuxParseStatus::NoBlockStartInfo => f.write_str("no-blkstart"),
            AuxParseStatus::UnsupportedSyntax => f.write_str("unsupported"),
            AuxParseStatus::SyntaxMismatch => f.write_str("syntax-mismatch"),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ExpStrategy {
    Reuse,
    D15,
    D25,
    D45,
}

impl ExpStrategy {
    fn from_bits(bits: u32) -> Result<Self, ParseError> {
        match bits {
            0 => Ok(Self::Reuse),
            1 => Ok(Self::D15),
            2 => Ok(Self::D25),
            3 => Ok(Self::D45),
            _ => Err(ParseError::InvalidHeader("expstr")),
        }
    }

    fn from_frame_code(code: u8, block: usize) -> Result<Self, ParseError> {
        FRM_EXP_STRATEGIES
            .get(code as usize)
            .and_then(|row| row.get(block))
            .copied()
            .ok_or(ParseError::InvalidHeader("frm-expstr"))
            .and_then(|value| Self::from_bits(value as u32))
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Error)]
/// Parse errors returned by the low-level access-unit inspection and decode helpers.
pub enum ParseError {
    #[error("short-packet")]
    ShortPacket,
    #[error("bad-syncword")]
    BadSyncword,
    #[error("not-eac3")]
    NotEac3,
    #[error("invalid-header:{0}")]
    InvalidHeader(&'static str),
    #[error("unsupported-feature:{0}")]
    UnsupportedFeature(&'static str),
    #[error("truncated-frame expected={expected} available={available}")]
    TruncatedFrame { expected: usize, available: usize },
    #[error("trailing-data expected={expected} provided={provided}")]
    TrailingData { expected: usize, provided: usize },
}

#[derive(Debug, Clone, PartialEq, Eq)]
/// Lightweight description of one EMDF payload inside an access unit.
pub struct PayloadInfo {
    pub emdf_block_index: usize,
    pub payload_id: u8,
    pub payload_size_bytes: usize,
    pub sample_offset: Option<u16>,
}

impl PayloadInfo {
    /// Human-readable payload kind derived from `payload_id`.
    pub fn payload_name(&self) -> &'static str {
        payload_name(self.payload_id)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
/// One recovered skip-field payload.
pub struct SkipFieldInfo {
    pub block_index: Option<usize>,
    pub bit_offset: usize,
    pub bytes: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq)]
/// Parsed EMDF payload plus its raw bytes.
pub struct EmdfPayloadInfo {
    pub info: PayloadInfo,
    pub bytes: Vec<u8>,
    pub parsed: ParsedEmdfPayloadData,
    pub parse_error: Option<ParseError>,
}

impl EmdfPayloadInfo {
    /// Human-readable payload kind derived from [`PayloadInfo::payload_id`].
    pub fn payload_name(&self) -> &'static str {
        self.info.payload_name()
    }

    /// Short one-line summary suitable for logs and debugging output.
    pub fn short_summary(&self) -> Option<String> {
        self.parsed.short_summary()
    }
}

#[derive(Debug, Clone, PartialEq)]
/// One EMDF block recovered from the frame or auxiliary data.
pub struct EmdfBlockInfo {
    pub sync_offset: usize,
    pub payloads: Vec<EmdfPayloadInfo>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TransientProcessorInfo {
    pub location: u16,
    pub length: u8,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AudioFrameInfo {
    pub exponent_strategies_embedded: bool,
    pub adaptive_hybrid_transform_enabled: bool,
    /// Whether the coupling channel carries its mantissas as an AHT payload in
    /// block 0 (`chahtinu` for the coupling channel).
    pub coupling_uses_aht: bool,
    /// Per fullband channel `chahtinu` flag.
    pub channel_uses_aht: Vec<bool>,
    /// `chahtinu` flag for the LFE channel.
    pub lfe_uses_aht: bool,
    pub snr_offset_strategy: u8,
    pub transient_processing_enabled: bool,
    pub block_switching_enabled: bool,
    pub dithering_enabled: bool,
    pub bit_allocation_mode_enabled: bool,
    pub frame_gain_syntax_enabled: bool,
    pub delta_bit_allocation_enabled: bool,
    pub skip_field_syntax_enabled: bool,
    pub spectral_extension_attenuation_enabled: bool,
    pub coupling_strategy_updates: Vec<bool>,
    pub coupling_in_use: Vec<bool>,
    pub coupling_exponent_strategy: Vec<Option<ExpStrategy>>,
    pub channel_exponent_strategy: Vec<Vec<ExpStrategy>>,
    pub lfe_exponent_strategy: Vec<bool>,
    pub converter_exponent_strategy_present: bool,
    pub converter_exponent_strategy: Vec<u8>,
    pub frame_csnr_offset: Option<u8>,
    pub frame_fsnr_offset: Option<u8>,
    pub transient_processors: Vec<Option<TransientProcessorInfo>>,
    pub spectral_extension_attenuation: Vec<Option<u8>>,
    pub block_start_info_present: bool,
    pub block_start_info_bit_len: usize,
    pub block_payload_start_bit_offset: usize,
}

impl AudioFrameInfo {
    /// Make `self` a copy of `source`, reusing `self`'s vectors: the decoder
    /// copies each frame's fields into the one it updates block by block.
    /// `source` is destructured, so a field added to the struct and not here
    /// does not compile.
    fn copy_from(&mut self, source: &Self) {
        let Self {
            exponent_strategies_embedded,
            adaptive_hybrid_transform_enabled,
            coupling_uses_aht,
            channel_uses_aht,
            lfe_uses_aht,
            snr_offset_strategy,
            transient_processing_enabled,
            block_switching_enabled,
            dithering_enabled,
            bit_allocation_mode_enabled,
            frame_gain_syntax_enabled,
            delta_bit_allocation_enabled,
            skip_field_syntax_enabled,
            spectral_extension_attenuation_enabled,
            coupling_strategy_updates,
            coupling_in_use,
            coupling_exponent_strategy,
            channel_exponent_strategy,
            lfe_exponent_strategy,
            converter_exponent_strategy_present,
            converter_exponent_strategy,
            frame_csnr_offset,
            frame_fsnr_offset,
            transient_processors,
            spectral_extension_attenuation,
            block_start_info_present,
            block_start_info_bit_len,
            block_payload_start_bit_offset,
        } = source;
        self.exponent_strategies_embedded = *exponent_strategies_embedded;
        self.adaptive_hybrid_transform_enabled = *adaptive_hybrid_transform_enabled;
        self.coupling_uses_aht = *coupling_uses_aht;
        self.channel_uses_aht.clone_from(channel_uses_aht);
        self.lfe_uses_aht = *lfe_uses_aht;
        self.snr_offset_strategy = *snr_offset_strategy;
        self.transient_processing_enabled = *transient_processing_enabled;
        self.block_switching_enabled = *block_switching_enabled;
        self.dithering_enabled = *dithering_enabled;
        self.bit_allocation_mode_enabled = *bit_allocation_mode_enabled;
        self.frame_gain_syntax_enabled = *frame_gain_syntax_enabled;
        self.delta_bit_allocation_enabled = *delta_bit_allocation_enabled;
        self.skip_field_syntax_enabled = *skip_field_syntax_enabled;
        self.spectral_extension_attenuation_enabled = *spectral_extension_attenuation_enabled;
        self.coupling_strategy_updates
            .clone_from(coupling_strategy_updates);
        self.coupling_in_use.clone_from(coupling_in_use);
        self.coupling_exponent_strategy
            .clone_from(coupling_exponent_strategy);
        self.channel_exponent_strategy
            .clone_from(channel_exponent_strategy);
        self.lfe_exponent_strategy.clone_from(lfe_exponent_strategy);
        self.converter_exponent_strategy_present = *converter_exponent_strategy_present;
        self.converter_exponent_strategy
            .clone_from(converter_exponent_strategy);
        self.frame_csnr_offset = *frame_csnr_offset;
        self.frame_fsnr_offset = *frame_fsnr_offset;
        self.transient_processors.clone_from(transient_processors);
        self.spectral_extension_attenuation
            .clone_from(spectral_extension_attenuation);
        self.block_start_info_present = *block_start_info_present;
        self.block_start_info_bit_len = *block_start_info_bit_len;
        self.block_payload_start_bit_offset = *block_payload_start_bit_offset;
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct BlockDrcInfo {
    pub dynamic_range_exists: [bool; 2],
    pub dynamic_range_word: [u8; 2],
}

#[derive(Debug, Clone, PartialEq)]
/// Parsed summary for one complete E-AC-3 access unit.
///
/// The struct keeps both header-level information and any recovered EMDF payloads so callers can
/// choose how deep they want to inspect the frame before moving on to PCM decoding.
pub struct AccessUnitInfo {
    pub frame_size: usize,
    pub bitstream_id: u8,
    pub frame_type: FrameType,
    pub substreamid: u8,
    pub sample_rate: u32,
    pub num_blocks: u8,
    pub channel_mode: u8,
    pub channels: u8,
    pub fullband_channels: u8,
    pub lfe_on: bool,
    /// Dependent-substream custom channel map (16-bit `chanmap`), when present
    /// (`strmtyp == dependent` and `chanmape == 1`). Identifies the extra
    /// speaker positions this dependent substream carries (e.g. the back
    /// surrounds for a 7.1 extension). `None` for independent / AC-3 frames.
    pub dependent_channel_map: Option<u16>,
    pub dialogue_normalization: [i8; 2],
    pub heavy_compression_exists: [bool; 2],
    pub heavy_compression_word: [u8; 2],
    pub addbsi_present: bool,
    pub extension_type_a: bool,
    pub complexity_index_type_a: u8,
    pub mixing_metadata_present: bool,
    pub informational_metadata_present: bool,
    pub addbsi_bytes: Vec<u8>,
    pub body_start_bit_offset: usize,
    pub audio_frame: AudioFrameInfo,
    pub block_drc: Vec<BlockDrcInfo>,
    pub skip_fields: Vec<SkipFieldInfo>,
    pub trailing_aux_data: Vec<u8>,
    pub aux_data: Vec<u8>,
    pub aux_parse_status: AuxParseStatus,
    pub emdf_source: EmdfSource,
    pub emdf_blocks: Vec<EmdfBlockInfo>,
    pub emdf_block_count: usize,
    pub first_emdf_sync_offset: Option<usize>,
}

impl AccessUnitInfo {
    /// Iterate over all EMDF payloads in block order.
    pub fn payloads(&self) -> impl Iterator<Item = &EmdfPayloadInfo> {
        self.emdf_blocks
            .iter()
            .flat_map(|block| block.payloads.iter())
    }

    /// Number of EMDF payloads that failed to parse after their bytes were recovered.
    pub fn payload_parse_error_count(&self) -> usize {
        self.payloads()
            .filter(|payload| payload.parse_error.is_some())
            .count()
    }

    /// Number of JOC payloads present in this access unit.
    pub fn joc_payload_count(&self) -> usize {
        self.payloads()
            .filter(|payload| payload.info.payload_id == 14)
            .count()
    }

    /// First JOC payload parsed out of this access unit, if any.
    ///
    /// The payload is decoded during inspection, so callers that only need the
    /// header it declares — the downmix configuration, the object count — can
    /// read it here instead of parsing the access unit again.
    pub fn first_joc_payload(&self) -> Option<&JocPayload> {
        self.payloads().find_map(|payload| match &payload.parsed {
            ParsedEmdfPayloadData::Joc(joc) => Some(joc),
            _ => None,
        })
    }

    /// Number of OAMD payloads present in this access unit.
    pub fn oamd_payload_count(&self) -> usize {
        self.payloads()
            .filter(|payload| payload.info.payload_id == 11)
            .count()
    }

    /// Total recovered skip-field bytes across all blocks.
    pub fn skip_field_bytes_len(&self) -> usize {
        self.skip_fields.iter().map(|field| field.bytes.len()).sum()
    }

    /// Compact text summary intended for logs and offline comparison tools.
    pub fn summary(&self) -> String {
        let coupling_blocks = self
            .audio_frame
            .coupling_in_use
            .iter()
            .filter(|in_use| **in_use)
            .count();

        let mut out = format!(
            "frame={} bsid={} type={} ssid={} sr={} blocks={} acmod={} ch={} lfe={} addbsi={} extA={} complexity={} body={}bit block0={}bit expmode={} skipfield={} cpl={}/{} aux={}B skip={}B/{}blk auxparse={} emdfsrc={} emdf={} payloads={} joc={} oamd={}",
            self.frame_size,
            self.bitstream_id,
            self.frame_type,
            self.substreamid,
            self.sample_rate,
            self.num_blocks,
            self.channel_mode,
            self.channels,
            if self.lfe_on { 1 } else { 0 },
            if self.addbsi_present { 1 } else { 0 },
            if self.extension_type_a { 1 } else { 0 },
            self.complexity_index_type_a,
            self.body_start_bit_offset,
            self.audio_frame.block_payload_start_bit_offset,
            if self.audio_frame.exponent_strategies_embedded {
                "per-block"
            } else {
                "frame-code"
            },
            if self.audio_frame.skip_field_syntax_enabled {
                1
            } else {
                0
            },
            coupling_blocks,
            self.num_blocks,
            self.aux_data.len(),
            self.skip_field_bytes_len(),
            self.skip_fields.len(),
            self.aux_parse_status,
            self.emdf_source,
            self.emdf_block_count,
            self.payloads().count(),
            self.joc_payload_count(),
            self.oamd_payload_count(),
        );

        let parse_error_count = self.payload_parse_error_count();
        if parse_error_count != 0 {
            out.push_str(&format!(" emdferr={parse_error_count}"));
        }

        if let Some(first_sync) = self.first_emdf_sync_offset {
            out.push_str(&format!(" first_sync={first_sync}"));
        }
        let mut payloads = self.payloads().peekable();
        if payloads.peek().is_some() {
            out.push_str(" payloads=[");
            for (index, payload) in payloads.enumerate() {
                if index != 0 {
                    out.push(',');
                }
                out.push_str(&format!(
                    "{}/{}:{}B",
                    payload.info.payload_id,
                    payload.payload_name(),
                    payload.info.payload_size_bytes
                ));
                if let Some(sample_offset) = payload.info.sample_offset {
                    out.push_str(&format!("@{sample_offset}"));
                }
                if let Some(summary) = payload.short_summary() {
                    out.push('{');
                    out.push_str(&summary);
                    out.push('}');
                }
                if let Some(err) = &payload.parse_error {
                    out.push('!');
                    out.push_str(&err.to_string());
                }
            }
            out.push(']');
        }
        out
    }
}

struct ParsedAudioFrame {
    info: AudioFrameInfo,
    block_start_bit_offsets: Option<Vec<usize>>,
}

/// Each fullband channel's end mantissa for one block. `acmod` allows at
/// most five fullband channels, so this lives on the stack.
struct BlockAllocationInfo {
    end_mantissas: [usize; MAX_FULLBAND_CHANNELS],
    channels: usize,
}

impl BlockAllocationInfo {
    fn new(end_mantissas: &[usize]) -> Self {
        let mut stored = [0; MAX_FULLBAND_CHANNELS];
        stored[..end_mantissas.len()].copy_from_slice(end_mantissas);
        Self {
            end_mantissas: stored,
            channels: end_mantissas.len(),
        }
    }

    fn channel_end_mantissas(&self) -> &[usize] {
        &self.end_mantissas[..self.channels]
    }
}

/// The most fullband channels an `acmod` describes (3/2).
const MAX_FULLBAND_CHANNELS: usize = 5;

#[derive(Debug, Default)]
struct TrailingAuxDataInfo {
    start_bit_offset: usize,
    bytes: Vec<u8>,
}

#[derive(Debug, Clone)]
struct BlockSyntaxState {
    /// AHT pre-mantissas decoded from block 0, indexed `[channel][bin][block]`
    /// for fullband channels plus dedicated buffers for the coupling and LFE
    /// channels. Empty until the stream actually uses AHT; sized once and
    /// reused afterwards.
    aht_channel_pre_mantissas: Vec<Vec<[i32; 6]>>,
    aht_coupling_pre_mantissas: Vec<[i32; 6]>,
    aht_lfe_pre_mantissas: Vec<[i32; 6]>,
    /// The transform coefficients of the block being decoded, kept between
    /// blocks so no block starts by zeroing them (every decoder writes its
    /// whole target). Taken out for the length of a block; a clone of the
    /// state starts without it.
    coefficients: CoefficientScratch,
    bit_allocation_params: BitAllocationParams,
    /// Per-channel end mantissa, refreshed only when a channel transmits new
    /// exponents and reused across `Reuse` blocks (FFmpeg `end_freq`).
    channel_end_mantissas: Vec<usize>,
    coupling_allocation: AllocationState,
    coupling_coordinates: Vec<[f32; DEF_CPL_BNDSTRC.len()]>,
    coupling_delta_bit_allocation: DeltaBitAllocationState,
    channel_allocations: Vec<AllocationState>,
    channel_delta_bit_allocation: Vec<DeltaBitAllocationState>,
    cpl_fast_leak: i32,
    cpl_fgain_code: u8,
    cpl_fsnr_offset: i32,
    cpl_slow_leak: i32,
    channel_fgain_codes: Vec<u8>,
    channel_fsnr_offsets: Vec<i32>,
    chbwcod: Vec<u8>,
    chincpl: Vec<bool>,
    chinspx: Vec<bool>,
    csnr_offset: i32,
    cplbegf: usize,
    cpl_band_struct: [bool; DEF_CPL_BNDSTRC.len()],
    cplendf: usize,
    ecplinu: bool,
    first_cpl_coords: Vec<bool>,
    first_cpl_leak: bool,
    first_spx_coords: Vec<bool>,
    lfe_allocation: Option<AllocationState>,
    lfe_fgain_code: u8,
    lfe_fsnr_offset: i32,
    ncplbnd: usize,
    ncplsubnd: usize,
    phsflginu: bool,
    /// Stereo rematrixing (2/0 mode only): number of active rematrixing bands
    /// and the per-band flags. Persist across blocks (reused when a block omits
    /// the strategy); re-established by block 0 of every frame.
    num_rematrixing_bands: usize,
    rematrixing_flags: [bool; REMATRIX_BAND_TAB.len() - 1],
    sample_rate_index: usize,
    spxbegf: usize,
    spx_begin_subbnd: usize,
    spx_end_subbnd: usize,
    spx_in_use: bool,
    nspxbnds: usize,
    /// Persistent SPX banding structure, indexed by absolute subband
    /// (FFmpeg `spx_band_struct`).
    spx_band_struct: [bool; SPX_MAX_SUBBANDS],
    /// Bin count of each SPX band, derived from the banding structure.
    spx_band_sizes: Vec<usize>,
    /// First bin of the copy region the extension is synthesized from.
    spx_dst_start_freq: usize,
    /// One past the last extension bin (used for the noise-blend ratio).
    spx_dst_end_freq: usize,
    /// Per-channel, per-band signal scale: SPX coordinate times the signal
    /// blending factor `sqrt(1 - nratio)`.
    spx_signal_blend: Vec<Vec<f32>>,
    /// Per-channel, per-band noise scale: SPX coordinate times the ATSC A/52
    /// Annex E noise blending factor `sqrt(3 * nratio)`.
    spx_noise_blend: Vec<Vec<f32>>,
    /// Deterministic per-decoder PRNG for SPX RMS-scaled noise injection.
    /// Preserved across `clear_spx` and reseeded on `BlockSyntaxState::new`
    /// (`CoreDecodeState::reset` / `reconfigure`).
    spx_noise_prng: SpxNoisePrng,
}

/// Deterministic zero-dependency SplitMix64 PRNG for E-AC-3 SPX noise
/// blending, producing uniform zero-mean samples in `[-1.0, 1.0]` (variance
/// `1/3`, matching the `sqrt(3 * nratio)` ATSC A/52 Annex E noise factor).
#[derive(Debug, Clone)]
struct SpxNoisePrng(u64);

impl SpxNoisePrng {
    const INITIAL_SEED: u64 = 0x5350_584E_4F49_5345; // "SPXNOISE"

    fn new() -> Self {
        Self(Self::INITIAL_SEED)
    }

    fn next_u64(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }

    fn next_uniform_bipolar(&mut self) -> f32 {
        let bits = (self.next_u64() >> 40) as u32;
        (bits as f32 / ((1u32 << 24) - 1) as f32) * 2.0 - 1.0
    }
}

/// One block's transform coefficients: a fullband channel's (two in 2/0
/// mode, where rematrixing needs both before either is transformed; the LFE
/// takes the first once the fullband channels are done) and the coupling
/// channel's.
#[derive(Debug, Default)]
struct CoefficientScratch(Option<Box<BlockCoefficients>>);

#[derive(Debug)]
struct BlockCoefficients {
    channel: [[f32; 256]; 2],
    coupling: [f32; 256],
}

impl CoefficientScratch {
    /// The buffers, allocated the first time they are asked for. Their
    /// content is whatever the last block left: a decoder writes all of its
    /// target before anything reads it.
    fn take(&mut self) -> Box<BlockCoefficients> {
        self.0.take().unwrap_or_else(|| {
            Box::new(BlockCoefficients {
                channel: [[0.0; 256]; 2],
                coupling: [0.0; 256],
            })
        })
    }

    fn put_back(&mut self, coefficients: Box<BlockCoefficients>) {
        self.0 = Some(coefficients);
    }
}

impl Clone for CoefficientScratch {
    fn clone(&self) -> Self {
        Self(None)
    }
}

impl BlockSyntaxState {
    fn new(fullband_channels: usize, lfe_on: bool, sample_rate_index: usize) -> Self {
        Self {
            aht_channel_pre_mantissas: vec![Vec::new(); fullband_channels],
            aht_coupling_pre_mantissas: Vec::new(),
            aht_lfe_pre_mantissas: Vec::new(),
            coefficients: CoefficientScratch::default(),
            bit_allocation_params: BitAllocationParams::default(),
            channel_end_mantissas: vec![0; fullband_channels],
            coupling_allocation: AllocationState::new(),
            coupling_coordinates: vec![[0.0; DEF_CPL_BNDSTRC.len()]; fullband_channels],
            coupling_delta_bit_allocation: DeltaBitAllocationState::default(),
            channel_allocations: (0..fullband_channels)
                .map(|_| AllocationState::new())
                .collect(),
            channel_delta_bit_allocation: (0..fullband_channels)
                .map(|_| DeltaBitAllocationState::default())
                .collect(),
            cpl_fast_leak: 0,
            cpl_fgain_code: 4,
            cpl_fsnr_offset: 0,
            cpl_slow_leak: 0,
            channel_fgain_codes: vec![4; fullband_channels],
            channel_fsnr_offsets: vec![0; fullband_channels],
            chbwcod: vec![0; fullband_channels],
            chincpl: vec![false; fullband_channels],
            chinspx: vec![false; fullband_channels],
            csnr_offset: 0,
            cplbegf: 0,
            cpl_band_struct: DEF_CPL_BNDSTRC,
            cplendf: 0,
            ecplinu: false,
            first_cpl_coords: vec![true; fullband_channels],
            first_cpl_leak: true,
            first_spx_coords: vec![true; fullband_channels],
            lfe_allocation: lfe_on.then(AllocationState::new),
            lfe_fgain_code: 4,
            lfe_fsnr_offset: 0,
            ncplbnd: 0,
            ncplsubnd: 0,
            phsflginu: false,
            num_rematrixing_bands: 0,
            rematrixing_flags: [false; REMATRIX_BAND_TAB.len() - 1],
            sample_rate_index,
            spxbegf: 0,
            spx_begin_subbnd: 0,
            spx_end_subbnd: 0,
            spx_in_use: false,
            nspxbnds: 0,
            spx_band_struct: DEF_SPX_BNDSTRC,
            spx_band_sizes: Vec::new(),
            spx_dst_start_freq: 0,
            spx_dst_end_freq: 0,
            spx_signal_blend: Vec::new(),
            spx_noise_blend: Vec::new(),
            spx_noise_prng: SpxNoisePrng::new(),
        }
    }

    fn clear_spx(&mut self) {
        self.spx_in_use = false;
        self.nspxbnds = 0;
        self.spx_begin_subbnd = 0;
        self.spx_end_subbnd = 0;
        self.spxbegf = 0;
        self.spx_band_sizes.clear();
        self.spx_dst_start_freq = 0;
        self.spx_dst_end_freq = 0;
        self.spx_signal_blend.clear();
        self.spx_noise_blend.clear();
        for in_use in &mut self.chinspx {
            *in_use = false;
        }
        for first in &mut self.first_spx_coords {
            *first = true;
        }
    }

    fn clear_coupling(&mut self) {
        self.ecplinu = false;
        self.cplbegf = 0;
        self.cplendf = 0;
        self.cpl_fast_leak = 0;
        self.cpl_fgain_code = 4;
        self.cpl_fsnr_offset = 0;
        self.cpl_slow_leak = 0;
        self.phsflginu = false;
        self.ncplbnd = 0;
        self.ncplsubnd = 0;
        self.coupling_delta_bit_allocation = DeltaBitAllocationState::default();
        self.coupling_allocation.clear_bap();
        for in_use in &mut self.chincpl {
            *in_use = false;
        }
        for first in &mut self.first_cpl_coords {
            *first = true;
        }
        self.first_cpl_leak = true;
    }

    fn reset_for_new_frame(&mut self) {
        self.first_cpl_coords.fill(true);
        self.first_cpl_leak = true;
        self.first_spx_coords.fill(true);
        self.cpl_band_struct = DEF_CPL_BNDSTRC;
        self.spx_band_struct = DEF_SPX_BNDSTRC;
    }
}

#[derive(Debug, Default)]
pub(crate) struct AuxDataDecodeState {
    fullband_channels: usize,
    lfe_on: bool,
    sample_rate_index: Option<usize>,
    block_syntax: Option<BlockSyntaxState>,
}

impl AuxDataDecodeState {
    pub(crate) fn reset(&mut self) {
        self.fullband_channels = 0;
        self.lfe_on = false;
        self.sample_rate_index = None;
        self.block_syntax = None;
    }

    fn prepare_block_syntax(
        &mut self,
        fullband_channels: usize,
        lfe_on: bool,
        sample_rate_index: usize,
    ) -> BlockSyntaxState {
        let needs_reset = self.sample_rate_index != Some(sample_rate_index)
            || self.fullband_channels != fullband_channels
            || self.lfe_on != lfe_on
            || self.block_syntax.is_none();
        if needs_reset {
            self.fullband_channels = fullband_channels;
            self.lfe_on = lfe_on;
            self.sample_rate_index = Some(sample_rate_index);
            self.block_syntax = Some(BlockSyntaxState::new(
                fullband_channels,
                lfe_on,
                sample_rate_index,
            ));
        }
        self.block_syntax
            .clone()
            .unwrap_or_else(|| BlockSyntaxState::new(fullband_channels, lfe_on, sample_rate_index))
    }

    fn commit_block_syntax(&mut self, state: BlockSyntaxState) {
        self.block_syntax = Some(state);
    }
}

#[derive(Debug, Default)]
pub(crate) struct CoreDecodeState {
    channel_mode: Option<u8>,
    fullband_channels: usize,
    lfe_on: bool,
    sample_rate_index: Option<usize>,
    block_syntax: Option<BlockSyntaxState>,
    imdct: Vec<ImdctState>,
    lfe_imdct: Option<ImdctState>,
    /// Deterministic PRNG for ATSC A/52 §7.3.4 `bap == 0` bin dithering.
    dither_rng: DitherRng,
    /// The frame's audio frame fields, which the block loop updates as it
    /// goes; kept between frames only so its vectors are reused.
    audio_frame: Option<AudioFrameInfo>,
}

impl CoreDecodeState {
    pub(crate) fn reset(&mut self) {
        self.channel_mode = None;
        self.fullband_channels = 0;
        self.lfe_on = false;
        self.sample_rate_index = None;
        self.block_syntax = None;
        self.imdct.clear();
        self.lfe_imdct = None;
        self.dither_rng.reset();
    }

    /// Snapshot of `state.spx_in_use` at the end of the most recently
    /// decoded block. Used by tools (e.g. `spx_probe`) to detect whether
    /// a stream actually exercises Spectral Extension.
    pub(crate) fn spx_in_use_snapshot(&self) -> bool {
        self.block_syntax
            .as_ref()
            .map(|b| b.spx_in_use)
            .unwrap_or(false)
    }

    /// Snapshot of `state.chinspx[ch]` at the end of the most recently
    /// decoded block. Empty slice if no block has been decoded yet.
    pub(crate) fn chinspx_snapshot(&self) -> &[bool] {
        self.block_syntax
            .as_ref()
            .map(|b| b.chinspx.as_slice())
            .unwrap_or(&[])
    }

    fn reconfigure(
        &mut self,
        channel_mode: u8,
        fullband_channels: usize,
        lfe_on: bool,
        sample_rate_index: usize,
    ) {
        let needs_reset = self.channel_mode != Some(channel_mode)
            || self.sample_rate_index != Some(sample_rate_index)
            || self.fullband_channels != fullband_channels
            || self.lfe_on != lfe_on
            || self.block_syntax.is_none();
        if needs_reset {
            self.channel_mode = Some(channel_mode);
            self.fullband_channels = fullband_channels;
            self.lfe_on = lfe_on;
            self.sample_rate_index = Some(sample_rate_index);
            self.block_syntax = Some(BlockSyntaxState::new(
                fullband_channels,
                lfe_on,
                sample_rate_index,
            ));
            self.imdct = (0..fullband_channels).map(|_| ImdctState::new()).collect();
            self.lfe_imdct = lfe_on.then(ImdctState::new);
            self.dither_rng.reset();
        }
    }
}

/// Parse one complete access unit without keeping any cross-frame state.
///
/// Use this helper for one-off inspection, tests, or tools that already manage stream boundaries
/// externally. Stateful callers should prefer [`crate::Decoder`].
pub fn inspect_access_unit(data: &[u8]) -> Result<AccessUnitInfo, ParseError> {
    let mut metadata_state = MetadataParseState::default();
    inspect_access_unit_with_metadata_state(data, &mut metadata_state, None)
}

/// Parse one complete legacy AC-3 access unit.
///
/// This path is intentionally narrow: it exposes the core PCM syntax needed by
/// E-AC-3 dependent/JOC streams that carry their 5.1 core as a legacy AC-3
/// syncframe.  Metadata/aux payload recovery remains E-AC-3 only.
pub fn inspect_legacy_ac3_access_unit(data: &[u8]) -> Result<AccessUnitInfo, ParseError> {
    if data.len() < 7 {
        return Err(ParseError::ShortPacket);
    }

    let mut reader = BitReader::new(data);
    let sync = reader.read_bits(16).ok_or(ParseError::ShortPacket)?;
    if sync != 0x0B77 {
        return Err(ParseError::BadSyncword);
    }

    reader.skip_bits(16).ok_or(ParseError::ShortPacket)?; // crc1
    let fscod = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as u8;
    let frmsizecod = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as u8;
    let sample_rate = *AC3_SAMPLE_RATES
        .get(usize::from(fscod))
        .ok_or(ParseError::InvalidHeader("sample-rate"))?;
    let frame_size = legacy_ac3_frame_size(fscod, frmsizecod)?;
    if data.len() < frame_size {
        return Err(ParseError::TruncatedFrame {
            expected: frame_size,
            available: data.len(),
        });
    }

    let frame = &data[..frame_size];
    let mut reader = BitReader::with_offset(frame, 40);
    let bitstream_id = reader.read_bits(5).ok_or(ParseError::ShortPacket)? as u8;
    if bitstream_id > 10 {
        return Err(ParseError::InvalidHeader("legacy-bsid"));
    }
    let substreamid = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8; // bsmod
    let channel_mode = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
    if (channel_mode & 0x01) != 0 && channel_mode != 1 {
        reader.skip_bits(2).ok_or(ParseError::ShortPacket)?; // cmixlev
    }
    if (channel_mode & 0x04) != 0 {
        reader.skip_bits(2).ok_or(ParseError::ShortPacket)?; // surmixlev
    }
    if channel_mode == 2 {
        reader.skip_bits(2).ok_or(ParseError::ShortPacket)?; // dsurmod
    }
    let lfe_on = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let fullband_channels = AC3_CHANNELS[channel_mode as usize];
    let channels = fullband_channels + u8::from(lfe_on);

    let (dialogue_normalization, heavy_compression_exists, heavy_compression_word) =
        legacy_ac3_volume_control(&mut reader, channel_mode)?;

    skip_legacy_ac3_bsi_tail_after_volume_control(&mut reader, channel_mode)?;
    let body_start_bit_offset = reader.position();
    let audio_frame =
        legacy_ac3_audio_frame_info(body_start_bit_offset, fullband_channels as usize, lfe_on);

    Ok(AccessUnitInfo {
        frame_size,
        bitstream_id,
        frame_type: FrameType::LegacyAc3,
        substreamid,
        sample_rate,
        num_blocks: 6,
        channel_mode,
        channels,
        fullband_channels,
        lfe_on,
        dependent_channel_map: None,
        dialogue_normalization,
        heavy_compression_exists,
        heavy_compression_word,
        addbsi_present: false,
        extension_type_a: false,
        complexity_index_type_a: 0,
        mixing_metadata_present: false,
        informational_metadata_present: false,
        addbsi_bytes: Vec::new(),
        body_start_bit_offset,
        audio_frame,
        block_drc: Vec::new(),
        skip_fields: Vec::new(),
        trailing_aux_data: Vec::new(),
        aux_data: Vec::new(),
        aux_parse_status: AuxParseStatus::Disabled,
        emdf_source: EmdfSource::None,
        emdf_blocks: Vec::new(),
        emdf_block_count: 0,
        first_emdf_sync_offset: None,
    })
}

/// Everything in an E-AC-3 access unit up to its audio blocks: the
/// syncinfo, bit stream information and audio frame fields, and the trailing
/// aux data located from the end of the frame. Reading it costs a few hundred
/// bits; the blocks behind it are what a walk or a decode then goes through.
struct AccessUnitPrefix<'a> {
    frame: &'a [u8],
    info: AccessUnitInfo,
    sample_rate_index: usize,
    block_start_bit_offsets: Option<Vec<usize>>,
    trailing_aux_data: TrailingAuxDataInfo,
}

fn parse_access_unit_prefix(data: &[u8]) -> Result<AccessUnitPrefix<'_>, ParseError> {
    if data.len() < 7 {
        return Err(ParseError::ShortPacket);
    }

    let mut reader = BitReader::new(data);
    let sync = reader.read_bits(16).ok_or(ParseError::ShortPacket)?;
    if sync != 0x0B77 {
        return Err(ParseError::BadSyncword);
    }

    let bitstream_id = (reader.show_bits(29).ok_or(ParseError::ShortPacket)? & 0x1F) as u8;
    if bitstream_id <= 10 {
        return Err(ParseError::NotEac3);
    }
    if bitstream_id > 16 {
        return Err(ParseError::InvalidHeader("bsid"));
    }

    reader.skip_bits(2).ok_or(ParseError::ShortPacket)?;
    reader.skip_bits(3).ok_or(ParseError::ShortPacket)?;
    let frame_size = ((reader.read_bits(11).ok_or(ParseError::ShortPacket)? as usize) + 1) << 1;
    if frame_size < 2 {
        return Err(ParseError::InvalidHeader("frame-size"));
    }

    let frame = &data[..frame_size.min(data.len())];
    let mut reader = BitReader::new(frame);
    let sync = reader.read_bits(16).ok_or(ParseError::ShortPacket)?;
    if sync != 0x0B77 {
        return Err(ParseError::BadSyncword);
    }

    let frame_type = match reader.read_bits(2).ok_or(ParseError::ShortPacket)? {
        0 => FrameType::Independent,
        1 => FrameType::Dependent,
        2 => FrameType::Ac3Convert,
        _ => return Err(ParseError::InvalidHeader("frame-type")),
    };

    let substreamid = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
    let frame_size_again =
        ((reader.read_bits(11).ok_or(ParseError::ShortPacket)? as usize) + 1) << 1;
    debug_assert_eq!(frame_size_again, frame_size);

    let sr_code = reader.read_bits(2).ok_or(ParseError::ShortPacket)?;
    let (sample_rate, num_blocks) = if sr_code == 3 {
        let sr_code2 = reader.read_bits(2).ok_or(ParseError::ShortPacket)?;
        if sr_code2 == 3 {
            return Err(ParseError::InvalidHeader("sample-rate"));
        }
        (AC3_SAMPLE_RATES[sr_code2 as usize] / 2, 6)
    } else {
        let num_blocks_code = reader.read_bits(2).ok_or(ParseError::ShortPacket)?;
        (
            AC3_SAMPLE_RATES[sr_code as usize],
            EAC3_BLOCKS[num_blocks_code as usize],
        )
    };
    let sample_rate_index =
        sample_rate_index(sample_rate).ok_or(ParseError::InvalidHeader("sample-rate"))?;

    let channel_mode = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
    let lfe_on = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let fullband_channels = AC3_CHANNELS[channel_mode as usize];
    let channels = fullband_channels + if lfe_on { 1 } else { 0 };

    reader.skip_bits(5).ok_or(ParseError::ShortPacket)?;

    let volume_programs = if channel_mode == 0 { 2 } else { 1 };
    let mut dialogue_normalization = [-31i8; 2];
    let mut heavy_compression_exists = [false; 2];
    let mut heavy_compression_word = [0u8; 2];
    for program in 0..volume_programs {
        let dialnorm = reader.read_bits(5).ok_or(ParseError::ShortPacket)? as i8;
        dialogue_normalization[program] = if dialnorm == 0 { -31 } else { -dialnorm };
        let compr_exists = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        heavy_compression_exists[program] = compr_exists;
        if compr_exists {
            heavy_compression_word[program] =
                reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8;
        }
    }

    let mut dependent_channel_map: Option<u16> = None;
    if matches!(frame_type, FrameType::Dependent)
        && reader.read_bit().ok_or(ParseError::ShortPacket)?
    {
        dependent_channel_map = Some(reader.read_bits(16).ok_or(ParseError::ShortPacket)? as u16);
    }

    let mixing_metadata_present = read_mixing_metadata(
        &mut reader,
        frame_type,
        channel_mode,
        lfe_on,
        num_blocks as usize,
        volume_programs,
    )?;

    let informational_metadata_present =
        read_informational_metadata(&mut reader, channel_mode, sample_rate, volume_programs)?;

    if matches!(frame_type, FrameType::Independent) && num_blocks != 6 {
        reader.skip_bits(1).ok_or(ParseError::ShortPacket)?;
    }

    if matches!(frame_type, FrameType::Ac3Convert) {
        let has_original_size = if num_blocks == 6 {
            true
        } else {
            reader.read_bit().ok_or(ParseError::ShortPacket)?
        };
        if has_original_size {
            reader.skip_bits(6).ok_or(ParseError::ShortPacket)?;
        }
    }

    let mut addbsi_bytes = Vec::new();
    let mut addbsi_present = false;
    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
        addbsi_present = true;
        let addbsi_len = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as usize + 1;
        addbsi_bytes = reader
            .read_bytes(addbsi_len)
            .ok_or(ParseError::ShortPacket)?;
    }

    let extension_type_a = addbsi_bytes.first().is_some_and(|byte| (byte & 0x01) != 0);
    let complexity_index_type_a = if extension_type_a {
        addbsi_bytes.get(1).copied().unwrap_or_default()
    } else {
        0
    };

    let body_start_bit_offset = reader.position();
    let mut body_reader = reader;
    body_reader.set_limit_bits(frame.len() * 8);
    let audio_frame = parse_audio_frame(
        &mut body_reader,
        frame_type,
        frame_size / 2,
        num_blocks as usize,
        channel_mode,
        fullband_channels as usize,
        lfe_on,
    )?;

    let trailing_aux_data = extract_trailing_aux_data(frame);

    Ok(AccessUnitPrefix {
        frame,
        info: AccessUnitInfo {
            frame_size,
            bitstream_id,
            frame_type,
            substreamid,
            sample_rate,
            num_blocks,
            channel_mode,
            channels,
            fullband_channels,
            lfe_on,
            dependent_channel_map,
            dialogue_normalization,
            heavy_compression_exists,
            heavy_compression_word,
            addbsi_present,
            extension_type_a,
            complexity_index_type_a,
            mixing_metadata_present,
            informational_metadata_present,
            addbsi_bytes,
            body_start_bit_offset,
            audio_frame: audio_frame.info,
            block_drc: Vec::new(),
            skip_fields: Vec::new(),
            trailing_aux_data: Vec::new(),
            aux_data: Vec::new(),
            aux_parse_status: AuxParseStatus::Disabled,
            emdf_source: EmdfSource::None,
            emdf_blocks: Vec::new(),
            emdf_block_count: 0,
            first_emdf_sync_offset: None,
        },
        sample_rate_index,
        block_start_bit_offsets: audio_frame.block_start_bit_offsets,
        trailing_aux_data,
    })
}

pub(crate) fn inspect_access_unit_with_metadata_state(
    data: &[u8],
    metadata_state: &mut MetadataParseState,
    mut aux_state: Option<&mut AuxDataDecodeState>,
) -> Result<AccessUnitInfo, ParseError> {
    let AccessUnitPrefix {
        frame,
        mut info,
        sample_rate_index,
        block_start_bit_offsets,
        trailing_aux_data,
    } = parse_access_unit_prefix(data)?;
    let AccessUnitInfo {
        frame_type,
        num_blocks,
        channel_mode,
        fullband_channels,
        lfe_on,
        ..
    } = info;
    let audio_frame = &info.audio_frame;

    let mut block_drc = Vec::with_capacity(num_blocks as usize);
    let mut skip_fields = Vec::new();
    let mut aux_parse_status = AuxParseStatus::Disabled;
    if audio_frame.skip_field_syntax_enabled {
        if num_blocks == 1 || block_start_bit_offsets.is_some() {
            match collect_skip_fields(
                frame,
                frame_type,
                num_blocks as usize,
                channel_mode,
                fullband_channels as usize,
                lfe_on,
                audio_frame,
                block_start_bit_offsets.as_deref(),
                trailing_aux_data.start_bit_offset,
                sample_rate_index,
                &mut block_drc,
            ) {
                Ok(fields) => {
                    skip_fields = fields;
                    aux_parse_status = AuxParseStatus::Extracted;
                }
                // TODO: Implement the remaining block syntaxes so real aux extraction works
                // without falling back to frame scanning on these streams.
                Err(ParseError::UnsupportedFeature(_)) => {
                    aux_parse_status = AuxParseStatus::UnsupportedSyntax
                }
                // TODO: Once the block walker covers more syntax, promote unexpected
                // syntax mismatches to hard parse failures instead of silent fallback.
                Err(ParseError::ShortPacket)
                | Err(ParseError::InvalidHeader("block-start-info")) => {
                    aux_parse_status = AuxParseStatus::SyntaxMismatch;
                }
                Err(err) => return Err(err),
            }
        } else {
            let mut walk_state = if let Some(state) = aux_state.as_deref_mut() {
                state.prepare_block_syntax(fullband_channels as usize, lfe_on, sample_rate_index)
            } else {
                BlockSyntaxState::new(fullband_channels as usize, lfe_on, sample_rate_index)
            };
            // Per FFmpeg eac3dec.c:507-511, the same per-frame state reset that
            // decode_core_pcm_frame_with_state_into applies must also run here:
            // reusing a stateful walk_state across access units (the aux-walk
            // path inside push_access_unit) preserves first_cpl_coords /
            // first_cpl_leak / first_spx_coords from the previous frame,
            // accumulating a per-frame bit drift that misreads chbwcod on
            // coupling-strategy-update-mid-frame patterns. Symptom: a frame
            // that decodes cleanly with a fresh decoder errors on
            // invalid-header:chbwcod when run through the live PipeWire chain.
            walk_state.reset_for_new_frame();
            match collect_skip_fields_without_block_start(
                frame,
                frame_type,
                num_blocks as usize,
                channel_mode,
                fullband_channels as usize,
                lfe_on,
                audio_frame,
                trailing_aux_data.start_bit_offset,
                &mut walk_state,
                &mut block_drc,
            ) {
                Ok(fields) => {
                    skip_fields = fields;
                    aux_parse_status = AuxParseStatus::Extracted;
                    if let Some(state) = aux_state.as_deref_mut() {
                        state.commit_block_syntax(walk_state);
                    }
                }
                Err(err @ ParseError::UnsupportedFeature(_)) => {
                    emit_aux_debug(format_args!(
                        "no-blkstart frame sequential parse error: {err}"
                    ));
                    // TODO: Delete this EMDF-anchored fallback once no-blkstrtinfo walking
                    // covers coupling/SPX and other remaining unsupported syntaxes.
                    if let Some(recovered_fields) = recover_skip_fields_from_emdf_markers(frame) {
                        skip_fields = recovered_fields;
                        aux_parse_status = AuxParseStatus::SyncAnchoredRecovery;
                    } else {
                        aux_parse_status = AuxParseStatus::UnsupportedSyntax;
                    }
                }
                Err(
                    err @ (ParseError::ShortPacket
                    | ParseError::InvalidHeader("block-end")
                    | ParseError::InvalidHeader("mantissa-range")
                    | ParseError::InvalidHeader("spx-range")
                    | ParseError::InvalidHeader("spx-copy-start")),
                ) => {
                    emit_aux_debug(format_args!(
                        "no-blkstart frame sequential parse error: {err}"
                    ));
                    if let Some(recovered_fields) = recover_skip_fields_from_emdf_markers(frame) {
                        skip_fields = recovered_fields;
                        aux_parse_status = AuxParseStatus::SyncAnchoredRecovery;
                    } else {
                        aux_parse_status = AuxParseStatus::NoBlockStartInfo;
                    }
                }
                Err(err) => return Err(err),
            }
        }
    } else {
        match collect_block_drc(
            frame,
            frame_type,
            num_blocks as usize,
            channel_mode,
            fullband_channels as usize,
            lfe_on,
            audio_frame,
            block_start_bit_offsets.as_deref(),
            trailing_aux_data.start_bit_offset,
            sample_rate_index,
            &mut block_drc,
        ) {
            Ok(()) => {}
            Err(err) => {
                emit_aux_debug(format_args!("block DRC parse error: {err}"));
            }
        }
    }

    info.block_drc = block_drc;
    info.skip_fields = skip_fields;
    info.aux_parse_status = aux_parse_status;
    finish_access_unit_info(&mut info, frame, trailing_aux_data, metadata_state);
    Ok(info)
}

/// Gather the aux data the skip fields and the frame's tail carry and parse
/// the EMDF in it, completing `info` once its blocks have been read.
fn finish_access_unit_info(
    info: &mut AccessUnitInfo,
    frame: &[u8],
    trailing_aux_data: TrailingAuxDataInfo,
    metadata_state: &mut MetadataParseState,
) {
    let skip_fields = &info.skip_fields;
    let mut aux_data = Vec::new();
    for field in skip_fields {
        aux_data.extend_from_slice(&field.bytes);
    }
    aux_data.extend_from_slice(&trailing_aux_data.bytes);

    let (emdf_source, emdf_blocks) = if aux_data.is_empty() {
        scan_frame_for_emdf(frame, metadata_state)
    } else {
        let emdf_blocks = scan_emdf_blocks_with_metadata_state(&aux_data, metadata_state);
        if emdf_blocks.is_empty() {
            scan_frame_for_emdf(frame, metadata_state)
        } else {
            (EmdfSource::AuxData, emdf_blocks)
        }
    };
    let first_emdf_sync_offset = emdf_blocks.first().map(|block| block.sync_offset);

    info.trailing_aux_data = trailing_aux_data.bytes;
    info.aux_data = aux_data;
    info.emdf_source = emdf_source;
    info.emdf_block_count = emdf_blocks.len();
    info.first_emdf_sync_offset = first_emdf_sync_offset;
    info.emdf_blocks = emdf_blocks;
}

/// Frame size of a legacy AC-3 syncframe; one table for the whole crate (the
/// raw extractor frames with it too), see [`crate::parser::legacy_ac3_frame_size`].
fn legacy_ac3_frame_size(fscod: u8, frmsizecod: u8) -> Result<usize, ParseError> {
    crate::parser::legacy_ac3_frame_size(fscod, frmsizecod)
        .ok_or(ParseError::InvalidHeader("frame-size"))
}

fn legacy_ac3_volume_control(
    reader: &mut BitReader<'_>,
    channel_mode: u8,
) -> Result<([i8; 2], [bool; 2], [u8; 2]), ParseError> {
    let mut dialogue_normalization = [-31i8; 2];
    let mut heavy_compression_exists = [false; 2];
    let mut heavy_compression_word = [0u8; 2];

    let volume_programs = if channel_mode == 0 { 2 } else { 1 };
    for program in 0..volume_programs {
        let dialnorm = reader.read_bits(5).ok_or(ParseError::ShortPacket)? as i8;
        dialogue_normalization[program] = if dialnorm == 0 { -31 } else { -dialnorm };

        let compr_exists = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        heavy_compression_exists[program] = compr_exists;
        if compr_exists {
            heavy_compression_word[program] =
                reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8;
        }
    }

    Ok((
        dialogue_normalization,
        heavy_compression_exists,
        heavy_compression_word,
    ))
}

fn skip_legacy_ac3_bsi_tail_after_volume_control(
    reader: &mut BitReader<'_>,
    channel_mode: u8,
) -> Result<(), ParseError> {
    let dual_mono = channel_mode == 0;
    skip_conditional_bits(reader, 8)?; // langcode/langcod
    if dual_mono {
        skip_conditional_bits(reader, 8)?; // langcod2e/langcod2
    }
    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
        reader.skip_bits(7).ok_or(ParseError::ShortPacket)?; // mixlevel + roomtyp
    }
    if dual_mono && reader.read_bit().ok_or(ParseError::ShortPacket)? {
        reader.skip_bits(7).ok_or(ParseError::ShortPacket)?; // mixlevel2 + roomtyp2
    }
    reader.skip_bits(2).ok_or(ParseError::ShortPacket)?; // copyrightb + origbs
    skip_conditional_bits(reader, 14)?; // timecod1e/timecod1
    skip_conditional_bits(reader, 14)?; // timecod2e/timecod2
    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
        let addbsil = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as usize + 1;
        reader
            .skip_bits(addbsil * 8)
            .ok_or(ParseError::ShortPacket)?;
    }
    Ok(())
}

fn legacy_ac3_audio_frame_info(
    block_payload_start_bit_offset: usize,
    fullband_channels: usize,
    lfe_on: bool,
) -> AudioFrameInfo {
    let num_blocks = 6usize;
    let lfe_exponent_strategy = if lfe_on {
        vec![false; num_blocks]
    } else {
        Vec::new()
    };
    AudioFrameInfo {
        exponent_strategies_embedded: true,
        adaptive_hybrid_transform_enabled: false,
        coupling_uses_aht: false,
        channel_uses_aht: vec![false; fullband_channels],
        lfe_uses_aht: false,
        snr_offset_strategy: 2,
        transient_processing_enabled: false,
        block_switching_enabled: true,
        dithering_enabled: true,
        bit_allocation_mode_enabled: true,
        frame_gain_syntax_enabled: false,
        delta_bit_allocation_enabled: true,
        skip_field_syntax_enabled: true,
        spectral_extension_attenuation_enabled: false,
        coupling_strategy_updates: vec![false; num_blocks],
        coupling_in_use: vec![false; num_blocks],
        coupling_exponent_strategy: vec![None; num_blocks],
        channel_exponent_strategy: vec![vec![ExpStrategy::Reuse; fullband_channels]; num_blocks],
        lfe_exponent_strategy,
        converter_exponent_strategy_present: false,
        converter_exponent_strategy: Vec::new(),
        frame_csnr_offset: None,
        frame_fsnr_offset: None,
        transient_processors: vec![None; fullband_channels],
        spectral_extension_attenuation: vec![None; fullband_channels],
        block_start_info_present: false,
        block_start_info_bit_len: 0,
        block_payload_start_bit_offset,
    }
}

fn read_mixing_metadata(
    reader: &mut BitReader<'_>,
    frame_type: FrameType,
    channel_mode: u8,
    lfe_on: bool,
    num_blocks: usize,
    volume_programs: usize,
) -> Result<bool, ParseError> {
    let enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if !enabled {
        return Ok(false);
    }

    if channel_mode > 2 {
        reader.skip_bits(2).ok_or(ParseError::ShortPacket)?;
    }
    if (channel_mode & 1) != 0 && channel_mode > 2 {
        reader.skip_bits(6).ok_or(ParseError::ShortPacket)?;
    }
    if (channel_mode & 0x4) != 0 {
        reader.skip_bits(6).ok_or(ParseError::ShortPacket)?;
    }
    if lfe_on && reader.read_bit().ok_or(ParseError::ShortPacket)? {
        reader.skip_bits(5).ok_or(ParseError::ShortPacket)?;
    }

    if matches!(frame_type, FrameType::Independent) {
        for _ in 0..volume_programs {
            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                reader.skip_bits(6).ok_or(ParseError::ShortPacket)?;
            }
        }
        if reader.read_bit().ok_or(ParseError::ShortPacket)? {
            reader.skip_bits(6).ok_or(ParseError::ShortPacket)?;
        }

        match reader.read_bits(2).ok_or(ParseError::ShortPacket)? {
            1 => reader.skip_bits(5).ok_or(ParseError::ShortPacket)?,
            2 => reader.skip_bits(12).ok_or(ParseError::ShortPacket)?,
            3 => {
                let mixdata_len = reader.read_bits(5).ok_or(ParseError::ShortPacket)? as usize + 2;
                reader
                    .skip_bits(mixdata_len * 8)
                    .ok_or(ParseError::ShortPacket)?;
            }
            _ => {}
        }

        if channel_mode < 2 {
            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                reader.skip_bits(14).ok_or(ParseError::ShortPacket)?;
            }
            if channel_mode == 0 && reader.read_bit().ok_or(ParseError::ShortPacket)? {
                reader.skip_bits(14).ok_or(ParseError::ShortPacket)?;
            }
        }

        if reader.read_bit().ok_or(ParseError::ShortPacket)? {
            if num_blocks == 1 {
                reader.skip_bits(5).ok_or(ParseError::ShortPacket)?;
            } else {
                for _ in 0..num_blocks {
                    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                        reader.skip_bits(5).ok_or(ParseError::ShortPacket)?;
                    }
                }
            }
        }
    }

    Ok(true)
}

fn read_informational_metadata(
    reader: &mut BitReader<'_>,
    channel_mode: u8,
    sample_rate: u32,
    volume_programs: usize,
) -> Result<bool, ParseError> {
    let enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if !enabled {
        return Ok(false);
    }

    reader.skip_bits(3).ok_or(ParseError::ShortPacket)?;
    reader.skip_bits(2).ok_or(ParseError::ShortPacket)?;
    if channel_mode == 2 {
        reader.skip_bits(4).ok_or(ParseError::ShortPacket)?;
    } else if channel_mode >= 6 {
        reader.skip_bits(2).ok_or(ParseError::ShortPacket)?;
    }

    for _ in 0..volume_programs {
        if reader.read_bit().ok_or(ParseError::ShortPacket)? {
            reader.skip_bits(8).ok_or(ParseError::ShortPacket)?;
        }
    }

    if (32_000..=48_000).contains(&sample_rate) {
        reader.skip_bits(1).ok_or(ParseError::ShortPacket)?;
    }

    Ok(true)
}

fn parse_audio_frame(
    reader: &mut BitReader<'_>,
    frame_type: FrameType,
    words_per_syncframe: usize,
    num_blocks: usize,
    channel_mode: u8,
    fullband_channels: usize,
    lfe_on: bool,
) -> Result<ParsedAudioFrame, ParseError> {
    let exponent_strategies_embedded = if num_blocks != 6 {
        true
    } else {
        reader.read_bit().ok_or(ParseError::ShortPacket)?
    };
    let adaptive_hybrid_transform_enabled = if num_blocks == 6 {
        reader.read_bit().ok_or(ParseError::ShortPacket)?
    } else {
        false
    };

    let snr_offset_strategy = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as u8;
    let transient_processing_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let block_switching_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let dithering_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let bit_allocation_mode_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let frame_gain_syntax_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let delta_bit_allocation_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let skip_field_syntax_enabled = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    let spectral_extension_attenuation_enabled =
        reader.read_bit().ok_or(ParseError::ShortPacket)?;

    let mut coupling_strategy_updates = vec![false; num_blocks];
    let mut coupling_in_use = vec![false; num_blocks];
    if channel_mode > 1 {
        coupling_strategy_updates[0] = true;
        coupling_in_use[0] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        for block in 1..num_blocks {
            coupling_strategy_updates[block] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            if coupling_strategy_updates[block] {
                coupling_in_use[block] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            } else {
                coupling_in_use[block] = coupling_in_use[block - 1];
            }
        }
    }

    let mut coupling_exponent_strategy = vec![None; num_blocks];
    let mut channel_exponent_strategy =
        vec![vec![ExpStrategy::Reuse; fullband_channels]; num_blocks];

    if exponent_strategies_embedded {
        for block in 0..num_blocks {
            if coupling_in_use[block] {
                coupling_exponent_strategy[block] = Some(ExpStrategy::from_bits(
                    reader.read_bits(2).ok_or(ParseError::ShortPacket)?,
                )?);
            }
            for channel in 0..fullband_channels {
                channel_exponent_strategy[block][channel] =
                    ExpStrategy::from_bits(reader.read_bits(2).ok_or(ParseError::ShortPacket)?)?;
            }
        }
    } else {
        let frame_coupling_code =
            if channel_mode > 1 && coupling_in_use.iter().any(|in_use| *in_use) {
                Some(reader.read_bits(5).ok_or(ParseError::ShortPacket)? as u8)
            } else {
                None
            };
        let mut frame_channel_codes = vec![0u8; fullband_channels];
        for code in &mut frame_channel_codes {
            *code = reader.read_bits(5).ok_or(ParseError::ShortPacket)? as u8;
        }

        for block in 0..num_blocks {
            if coupling_in_use[block] {
                if let Some(code) = frame_coupling_code {
                    coupling_exponent_strategy[block] =
                        Some(ExpStrategy::from_frame_code(code, block)?);
                }
            }
            for channel in 0..fullband_channels {
                channel_exponent_strategy[block][channel] =
                    ExpStrategy::from_frame_code(frame_channel_codes[channel], block)?;
            }
        }
    }

    let mut lfe_exponent_strategy = Vec::new();
    if lfe_on {
        lfe_exponent_strategy.reserve(num_blocks);
        for _ in 0..num_blocks {
            lfe_exponent_strategy.push(reader.read_bit().ok_or(ParseError::ShortPacket)?);
        }
    }

    let converter_exponent_strategy_present = matches!(frame_type, FrameType::Independent)
        && if num_blocks == 6 {
            true
        } else {
            reader.read_bit().ok_or(ParseError::ShortPacket)?
        };
    let mut converter_exponent_strategy = Vec::new();
    if converter_exponent_strategy_present {
        converter_exponent_strategy.reserve(fullband_channels);
        for _ in 0..fullband_channels {
            converter_exponent_strategy
                .push(reader.read_bits(5).ok_or(ParseError::ShortPacket)? as u8);
        }
    }

    // Determine which channels use AHT (`chahtinu`). The flag is only present
    // for channels whose exponent strategy reuses block 0's exponents in every
    // later block; the coupling channel additionally requires coupling in use
    // in all six blocks with no mid-frame strategy update. Mirrors FFmpeg
    // ff_eac3_parse_header's parse_aht_info section. `adaptive_hybrid_
    // transform_enabled` implies num_blocks == 6.
    let mut coupling_uses_aht = false;
    let mut channel_uses_aht = vec![false; fullband_channels];
    let mut lfe_uses_aht = false;
    if adaptive_hybrid_transform_enabled {
        if coupling_in_use.iter().all(|in_use| *in_use) {
            let eligible = (1..num_blocks).all(|blk| {
                !coupling_strategy_updates[blk]
                    && coupling_exponent_strategy[blk] == Some(ExpStrategy::Reuse)
            });
            if eligible {
                coupling_uses_aht = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            }
        }
        for channel in 0..fullband_channels {
            let eligible = (1..num_blocks)
                .all(|blk| channel_exponent_strategy[blk][channel] == ExpStrategy::Reuse);
            if eligible {
                channel_uses_aht[channel] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            }
        }
        if lfe_on {
            let eligible = (1..num_blocks).all(|blk| !lfe_exponent_strategy[blk]);
            if eligible {
                lfe_uses_aht = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            }
        }
    }

    let (frame_csnr_offset, frame_fsnr_offset) = if snr_offset_strategy == 0 {
        (
            Some(reader.read_bits(6).ok_or(ParseError::ShortPacket)? as u8),
            Some(reader.read_bits(4).ok_or(ParseError::ShortPacket)? as u8),
        )
    } else {
        (None, None)
    };

    let mut transient_processors = vec![None; fullband_channels];
    if transient_processing_enabled {
        for processor in &mut transient_processors {
            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                *processor = Some(TransientProcessorInfo {
                    location: reader.read_bits(10).ok_or(ParseError::ShortPacket)? as u16,
                    length: reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8,
                });
            }
        }
    }

    let mut spectral_extension_attenuation = vec![None; fullband_channels];
    if spectral_extension_attenuation_enabled {
        for attenuation in &mut spectral_extension_attenuation {
            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                *attenuation = Some(reader.read_bits(5).ok_or(ParseError::ShortPacket)? as u8);
            }
        }
    }

    let mut block_start_info_present = false;
    let mut block_start_info_bit_len = 0usize;
    let mut block_start_bit_offsets = None;
    if num_blocks != 1 && reader.read_bit().ok_or(ParseError::ShortPacket)? {
        block_start_info_present = true;
        let bits_per_block_start = 4 + log2_ceil(words_per_syncframe);
        block_start_info_bit_len = (num_blocks - 1) * bits_per_block_start;
        let mut offsets = Vec::with_capacity(num_blocks);
        for _ in 1..num_blocks {
            offsets.push(
                reader
                    .read_bits(bits_per_block_start)
                    .ok_or(ParseError::ShortPacket)? as usize,
            );
        }

        let mut resolved_offsets = Vec::with_capacity(num_blocks);
        resolved_offsets.push(reader.position());
        resolved_offsets.extend(offsets);
        if block_start_offsets_are_valid(&resolved_offsets, words_per_syncframe * 16) {
            block_start_bit_offsets = Some(resolved_offsets);
        }
    }

    Ok(ParsedAudioFrame {
        info: AudioFrameInfo {
            exponent_strategies_embedded,
            adaptive_hybrid_transform_enabled,
            coupling_uses_aht,
            channel_uses_aht,
            lfe_uses_aht,
            snr_offset_strategy,
            transient_processing_enabled,
            block_switching_enabled,
            dithering_enabled,
            bit_allocation_mode_enabled,
            frame_gain_syntax_enabled,
            delta_bit_allocation_enabled,
            skip_field_syntax_enabled,
            spectral_extension_attenuation_enabled,
            coupling_strategy_updates,
            coupling_in_use,
            coupling_exponent_strategy,
            channel_exponent_strategy,
            lfe_exponent_strategy,
            converter_exponent_strategy_present,
            converter_exponent_strategy,
            frame_csnr_offset,
            frame_fsnr_offset,
            transient_processors,
            spectral_extension_attenuation,
            block_start_info_present,
            block_start_info_bit_len,
            block_payload_start_bit_offset: reader.position(),
        },
        block_start_bit_offsets,
    })
}

fn block_start_offsets_are_valid(offsets: &[usize], frame_bits: usize) -> bool {
    if offsets.is_empty() || offsets[0] >= frame_bits {
        return false;
    }

    let mut previous = offsets[0];
    for &offset in &offsets[1..] {
        if offset <= previous || offset >= frame_bits {
            return false;
        }
        previous = offset;
    }
    true
}

fn extract_trailing_aux_data(frame: &[u8]) -> TrailingAuxDataInfo {
    let frame_bits = frame.len() * 8;
    let trailer_start = frame_bits.saturating_sub(32);
    if frame_bits < 32 {
        return TrailingAuxDataInfo {
            start_bit_offset: trailer_start,
            bytes: Vec::new(),
        };
    }

    let mut footer = BitReader::with_offset(frame, trailer_start);
    let aux_length = match footer.read_bits(14) {
        Some(length) => length as usize,
        None => {
            return TrailingAuxDataInfo {
                start_bit_offset: frame_bits,
                bytes: Vec::new(),
            };
        }
    };
    let aux_present = footer.read_bit().unwrap_or(false);
    if !aux_present {
        return TrailingAuxDataInfo {
            start_bit_offset: frame_bits,
            bytes: Vec::new(),
        };
    }

    // TODO: Reconfirm the trailer aux length unit against a second decoder reference.
    // Existing decoder implementations disagree around this field.
    let Some(aux_start_bit_offset) = trailer_start.checked_sub(aux_length * 8) else {
        return TrailingAuxDataInfo {
            start_bit_offset: frame_bits,
            bytes: Vec::new(),
        };
    };

    let mut reader = BitReader::with_offset(frame, aux_start_bit_offset);
    let bytes = reader.read_bytes(aux_length).unwrap_or_default();
    if bytes.len() != aux_length {
        return TrailingAuxDataInfo {
            start_bit_offset: frame_bits,
            bytes: Vec::new(),
        };
    }

    TrailingAuxDataInfo {
        start_bit_offset: aux_start_bit_offset,
        bytes,
    }
}

fn collect_skip_fields(
    frame: &[u8],
    frame_type: FrameType,
    num_blocks: usize,
    channel_mode: u8,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    block_start_bit_offsets: Option<&[usize]>,
    audio_payload_end_bit: usize,
    sample_rate_index: usize,
    block_drc: &mut Vec<BlockDrcInfo>,
) -> Result<Vec<SkipFieldInfo>, ParseError> {
    let block_starts = match (num_blocks, block_start_bit_offsets) {
        (1, _) => vec![audio_frame.block_payload_start_bit_offset],
        (_, Some(offsets)) if offsets.len() == num_blocks => offsets.to_vec(),
        _ => return Err(ParseError::InvalidHeader("block-start-info")),
    };

    if audio_payload_end_bit > frame.len() * 8 {
        return Err(ParseError::InvalidHeader("block-start-info"));
    }

    let mut state = BlockSyntaxState::new(fullband_channels, lfe_on, sample_rate_index);
    let mut audio_frame = audio_frame.clone();
    let mut skip_fields = Vec::new();
    for block in 0..num_blocks {
        let block_start = block_starts[block];
        let block_end = if block + 1 < block_starts.len() {
            block_starts[block + 1]
        } else {
            audio_payload_end_bit
        };
        if block_end < block_start {
            return Err(ParseError::InvalidHeader("block-start-info"));
        }

        let mut reader = BitReader::with_offset(frame, block_start);
        reader.set_limit_bits(block_end);
        if let Some(skip_field) = parse_block(
            &mut reader,
            block,
            frame_type,
            channel_mode,
            fullband_channels,
            lfe_on,
            &mut audio_frame,
            &mut state,
            false,
            Some(block_drc),
        )? {
            skip_fields.push(skip_field);
        }
    }

    Ok(skip_fields)
}

fn collect_skip_fields_without_block_start(
    frame: &[u8],
    frame_type: FrameType,
    num_blocks: usize,
    channel_mode: u8,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    audio_payload_end_bit: usize,
    state: &mut BlockSyntaxState,
    block_drc: &mut Vec<BlockDrcInfo>,
) -> Result<Vec<SkipFieldInfo>, ParseError> {
    let mut audio_frame = audio_frame.clone();
    let mut reader = BitReader::with_offset(frame, audio_frame.block_payload_start_bit_offset);
    reader.set_limit_bits(audio_payload_end_bit);

    let mut skip_fields = Vec::new();
    for block in 0..num_blocks {
        if let Some(skip_field) = parse_block(
            &mut reader,
            block,
            frame_type,
            channel_mode,
            fullband_channels,
            lfe_on,
            &mut audio_frame,
            state,
            true,
            Some(block_drc),
        )? {
            skip_fields.push(skip_field);
        }
        let skip_len = skip_fields
            .last()
            .filter(|field| field.block_index == Some(block))
            .map(|field| field.bytes.len())
            .unwrap_or(0);
        emit_aux_debug(format_args!(
            "no-blkstart block={block} pos={} skip={}B",
            reader.position(),
            skip_len,
        ));
    }

    if reader.position() > audio_payload_end_bit {
        emit_aux_debug(format_args!(
            "no-blkstart end mismatch pos={} expected={audio_payload_end_bit}",
            reader.position(),
        ));
        return Err(ParseError::InvalidHeader("block-end"));
    }

    if reader.position() < audio_payload_end_bit {
        emit_aux_debug(format_args!(
            "no-blkstart trailing-tail pos={} expected={audio_payload_end_bit}",
            reader.position(),
        ));
    }
    // Existing decoder implementations decode the declared blocks and then read the syncframe
    // tail from the back without asserting an exact forward reader end position. Keep that tail
    // tolerance until the footer / trailing aux layout is modeled precisely enough to tighten the
    // validation again.
    // TODO: Replace this tail tolerance with a verified syncframe footer parser.

    Ok(skip_fields)
}

fn collect_block_drc(
    frame: &[u8],
    frame_type: FrameType,
    num_blocks: usize,
    channel_mode: u8,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    block_start_bit_offsets: Option<&[usize]>,
    audio_payload_end_bit: usize,
    sample_rate_index: usize,
    block_drc: &mut Vec<BlockDrcInfo>,
) -> Result<(), ParseError> {
    if num_blocks == 1 || block_start_bit_offsets.is_some() {
        let _ = collect_skip_fields(
            frame,
            frame_type,
            num_blocks,
            channel_mode,
            fullband_channels,
            lfe_on,
            audio_frame,
            block_start_bit_offsets,
            audio_payload_end_bit,
            sample_rate_index,
            block_drc,
        )?;
    } else {
        let mut state = BlockSyntaxState::new(fullband_channels, lfe_on, sample_rate_index);
        let _ = collect_skip_fields_without_block_start(
            frame,
            frame_type,
            num_blocks,
            channel_mode,
            fullband_channels,
            lfe_on,
            audio_frame,
            audio_payload_end_bit,
            &mut state,
            block_drc,
        )?;
    }
    Ok(())
}

fn recover_skip_fields_from_emdf_markers(frame: &[u8]) -> Option<Vec<SkipFieldInfo>> {
    // TODO: Replace this EMDF-anchored recovery path with a full no-blkstrtinfo block walk.
    let mut recovered: Vec<SkipFieldInfo> = Vec::new();
    for emdf_block in scan_emdf_blocks(frame) {
        if let Some(skip_field) = recover_skip_field_before_offset(frame, emdf_block.sync_offset) {
            if !recovered
                .iter()
                .any(|existing| existing.bit_offset == skip_field.bit_offset)
            {
                recovered.push(skip_field);
            }
        }
    }

    if recovered.is_empty() {
        None
    } else {
        recovered.sort_by_key(|field| field.bit_offset);
        Some(recovered)
    }
}

fn recover_skip_field_before_offset(frame: &[u8], sync_offset: usize) -> Option<SkipFieldInfo> {
    let sync_bit_offset = sync_offset.checked_mul(8)?;
    let header_bit_offset = sync_bit_offset.checked_sub(10)?;
    let mut reader = BitReader::with_offset(frame, header_bit_offset);
    if !reader.read_bit()? {
        return None;
    }

    let skip_length = reader.read_bits(9)? as usize;
    let bytes = reader.read_bytes(skip_length)?;
    if bytes.len() != skip_length
        || bytes.first().copied() != Some(0x58)
        || bytes.get(1).copied() != Some(0x38)
    {
        return None;
    }
    if scan_emdf_blocks(&bytes).is_empty() {
        return None;
    }

    Some(SkipFieldInfo {
        block_index: None,
        bit_offset: sync_bit_offset,
        bytes,
    })
}

fn parse_block(
    reader: &mut BitReader<'_>,
    block: usize,
    frame_type: FrameType,
    channel_mode: u8,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &mut AudioFrameInfo,
    state: &mut BlockSyntaxState,
    consume_mantissas: bool,
    block_drc: Option<&mut Vec<BlockDrcInfo>>,
) -> Result<Option<SkipFieldInfo>, ParseError> {
    let block_start = reader.position();
    if audio_frame.block_switching_enabled {
        reader
            .skip_bits(fullband_channels)
            .ok_or(ParseError::ShortPacket)?;
    }
    if audio_frame.dithering_enabled {
        reader
            .skip_bits(fullband_channels)
            .ok_or(ParseError::ShortPacket)?;
    }

    let mut drc_info = BlockDrcInfo::default();
    drc_info.dynamic_range_exists[0] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if drc_info.dynamic_range_exists[0] {
        drc_info.dynamic_range_word[0] = reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8;
    }
    if channel_mode == 0 {
        drc_info.dynamic_range_exists[1] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        if drc_info.dynamic_range_exists[1] {
            drc_info.dynamic_range_word[1] =
                reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8;
        }
    }
    if let Some(block_drc) = block_drc {
        block_drc.push(drc_info);
    }

    if matches!(frame_type, FrameType::LegacyAc3) {
        read_legacy_ac3_coupling_strategy(
            reader,
            block,
            channel_mode,
            fullband_channels,
            audio_frame,
            state,
        )?;
        read_legacy_ac3_coupling_coordinates(
            reader,
            block,
            channel_mode,
            fullband_channels,
            audio_frame,
            state,
        )?;
        read_rematrixing(reader, block, channel_mode, false, audio_frame, state)?;
        read_legacy_ac3_exponent_strategies(reader, block, fullband_channels, lfe_on, audio_frame)?;
    } else {
        read_spx(reader, block, channel_mode, fullband_channels, state)?;
        read_coupling_strategy(
            reader,
            block,
            channel_mode,
            fullband_channels,
            audio_frame,
            state,
        )?;
        read_coupling_coordinates(
            reader,
            block,
            channel_mode,
            fullband_channels,
            audio_frame,
            state,
        )?;
        // Stereo rematrixing sits between the coupling coordinates and the
        // exponents; the walker used to skip it, desyncing every 2/0 block
        // that transmits a rematrixing strategy (up to 4 bits per block).
        read_rematrixing(reader, block, channel_mode, true, audio_frame, state)?;
    }
    let allocation = read_exponents(reader, block, fullband_channels, lfe_on, audio_frame, state)?;

    read_bit_allocation_params(reader, block, audio_frame, state)?;
    read_snr_offsets(
        reader,
        block,
        frame_type,
        fullband_channels,
        lfe_on,
        audio_frame,
        state,
    )?;
    if !matches!(frame_type, FrameType::LegacyAc3) {
        read_frame_gain_codes(reader, block, fullband_channels, lfe_on, audio_frame, state)?;
    }

    if matches!(frame_type, FrameType::Independent)
        && reader.read_bit().ok_or(ParseError::ShortPacket)?
    {
        reader.skip_bits(10).ok_or(ParseError::ShortPacket)?;
    }

    if matches!(frame_type, FrameType::LegacyAc3) {
        read_legacy_ac3_coupling_leak_info(reader, audio_frame.coupling_in_use[block], state)?;
    } else {
        read_coupling_leak_info(reader, audio_frame.coupling_in_use[block], state)?;
    }

    read_delta_bit_allocation(reader, block, fullband_channels, audio_frame, state)?;

    let mut skip_field = None;
    if audio_frame.skip_field_syntax_enabled && reader.read_bit().ok_or(ParseError::ShortPacket)? {
        let skip_length = reader.read_bits(9).ok_or(ParseError::ShortPacket)? as usize;
        let bit_offset = reader.position();
        let bytes = reader
            .read_bytes(skip_length)
            .ok_or(ParseError::ShortPacket)?;
        skip_field = Some(SkipFieldInfo {
            block_index: Some(block),
            bit_offset,
            bytes,
        });
    }

    let syntax_end = reader.position();
    if consume_mantissas {
        consume_block_mantissas(reader, block, lfe_on, audio_frame, state, &allocation)?;
    }
    let skip_bits = skip_field
        .as_ref()
        .map(|field| 10 + field.bytes.len() * 8)
        .unwrap_or(0);
    emit_aux_debug(format_args!(
        "block={block} parse start={block_start} syntax_end={syntax_end} end={} syntax_bits={} skip_bits={skip_bits} spx={} spxbegf={} spx_begin_sbnd={} chbwcod={:?} chexp={:?} lfeexp={}",
        reader.position(),
        syntax_end - block_start,
        state.spx_in_use as u8,
        state.spxbegf,
        state.spx_begin_subbnd,
        state.chbwcod,
        audio_frame.channel_exponent_strategy[block],
        audio_frame
            .lfe_exponent_strategy
            .get(block)
            .copied()
            .unwrap_or(false) as u8,
    ));

    Ok(skip_field)
}

fn skip_conditional_bits(reader: &mut BitReader<'_>, bits: usize) -> Result<(), ParseError> {
    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
        reader.skip_bits(bits).ok_or(ParseError::ShortPacket)?;
    }
    Ok(())
}

fn read_legacy_ac3_coupling_strategy(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    fullband_channels: usize,
    audio_frame: &mut AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    let update = reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if block == 0 && !update {
        return Err(ParseError::InvalidHeader("cplstrat"));
    }
    audio_frame.coupling_strategy_updates[block] = update;
    if update {
        let in_use = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        // Legacy AC-3 transmits cplstre/cplinu in every audblk regardless of
        // acmod — mono and dual-mono included (skipping them desyncs the whole
        // block). Coupling itself needs two full-bandwidth channels, so
        // cplinu=1 there is invalid data (FFmpeg errors identically).
        if in_use && channel_mode <= 1 {
            return Err(ParseError::InvalidHeader("cpl-mono"));
        }
        audio_frame.coupling_in_use[block] = in_use;
        state.ecplinu = false;
        if in_use {
            // Legacy AC-3 transmits `chincpl` per fbw channel even in 2/0 stereo;
            // only E-AC-3 forces both stereo channels into coupling without a bit
            // (FFmpeg ac3dec.c gates the no-read force path on `s->eac3`). Reading
            // it unconditionally here keeps the bitstream aligned for 2/0 AC-3.
            for channel in 0..fullband_channels {
                state.chincpl[channel] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            }

            state.phsflginu = if channel_mode == 2 {
                reader.read_bit().ok_or(ParseError::ShortPacket)?
            } else {
                false
            };
            if channel_mode == 2 && !state.phsflginu {
                clear_stereo_coupling_phase_signs(state);
            }
            state.cplbegf = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as usize;
            state.cplendf = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as usize;
            // The coupled subband range is [cplbegf, cplendf + 3), so
            // `cplendf < cplbegf` alone is legal (high-band coupling with up to
            // 2 subbands). Only an empty range is invalid, and it must be a
            // hard error: bailing out mid-syntax would desync every field
            // after cplbndstrc (FFmpeg ac3dec.c rejects
            // `cpl_start_subband >= cpl_end_subband` the same way).
            if state.cplbegf >= state.cplendf + 3 {
                return Err(ParseError::InvalidHeader("cpl-band-range"));
            }
            state.ncplsubnd = 3 + state.cplendf - state.cplbegf;
            state.ncplbnd = state.ncplsubnd;
            for band in 1..state.ncplsubnd {
                let index = state.cplbegf + band;
                let band_reuse = reader.read_bit().ok_or(ParseError::ShortPacket)?;
                let Some(slot) = state.cpl_band_struct.get_mut(index) else {
                    return Err(ParseError::InvalidHeader("cplbndstrc"));
                };
                *slot = band_reuse;
                if band_reuse {
                    state.ncplbnd -= 1;
                }
            }
        } else {
            state.clear_coupling();
        }
    } else {
        audio_frame.coupling_in_use[block] = audio_frame.coupling_in_use[block - 1];
    }

    Ok(())
}

fn read_legacy_ac3_exponent_strategies(
    reader: &mut BitReader<'_>,
    block: usize,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &mut AudioFrameInfo,
) -> Result<(), ParseError> {
    if audio_frame.coupling_in_use[block] {
        audio_frame.coupling_exponent_strategy[block] = Some(ExpStrategy::from_bits(
            reader.read_bits(2).ok_or(ParseError::ShortPacket)?,
        )?);
    } else {
        audio_frame.coupling_exponent_strategy[block] = None;
    }

    for channel in 0..fullband_channels {
        audio_frame.channel_exponent_strategy[block][channel] =
            ExpStrategy::from_bits(reader.read_bits(2).ok_or(ParseError::ShortPacket)?)?;
    }
    if lfe_on {
        audio_frame.lfe_exponent_strategy[block] =
            reader.read_bit().ok_or(ParseError::ShortPacket)?;
    }

    Ok(())
}

fn decode_coupling_coordinate(exponent: i32, mantissa: i32, master_coord: i32) -> f32 {
    let (base, power) = if exponent < 15 {
        (mantissa + 16, -2 - exponent - master_coord)
    } else {
        (mantissa, -16 - master_coord)
    };
    (base as f32) * 2.0_f32.powi(power)
}

fn coupling_start_mantissa(state: &BlockSyntaxState) -> usize {
    37 + 12 * state.cplbegf
}

fn read_coupling_leak_info(
    reader: &mut BitReader<'_>,
    coupling_in_use: bool,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if !coupling_in_use {
        return Ok(());
    }

    let coupling_leak_present = if state.first_cpl_leak {
        state.first_cpl_leak = false;
        true
    } else {
        reader.read_bit().ok_or(ParseError::ShortPacket)?
    };
    if coupling_leak_present {
        state.cpl_fast_leak =
            ((reader.read_bits(3).ok_or(ParseError::ShortPacket)? as i32) << 8) + 768;
        state.cpl_slow_leak =
            ((reader.read_bits(3).ok_or(ParseError::ShortPacket)? as i32) << 8) + 768;
    }

    Ok(())
}

fn read_legacy_ac3_coupling_leak_info(
    reader: &mut BitReader<'_>,
    coupling_in_use: bool,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if !coupling_in_use {
        return Ok(());
    }

    if reader.read_bit().ok_or(ParseError::ShortPacket)? {
        state.cpl_fast_leak =
            ((reader.read_bits(3).ok_or(ParseError::ShortPacket)? as i32) << 8) + 768;
        state.cpl_slow_leak =
            ((reader.read_bits(3).ok_or(ParseError::ShortPacket)? as i32) << 8) + 768;
    }

    Ok(())
}

fn coupling_end_mantissa(state: &BlockSyntaxState) -> Result<usize, ParseError> {
    if state.ecplinu {
        let begin = *ECPL_SUBBAND_TAB
            .get(state.cplbegf)
            .ok_or(ParseError::InvalidHeader("ecplbegf"))?;
        let end = *ECPL_SUBBAND_TAB
            .get(state.cplendf)
            .ok_or(ParseError::InvalidHeader("ecplendf"))?;
        if end < begin {
            return Err(ParseError::InvalidHeader("ecplendf"));
        }
        Ok(end)
    } else {
        Ok(37 + 12 * (state.cplendf + 3))
    }
}

fn allocate_coupling_channel(state: &mut BlockSyntaxState, aht: bool) -> Result<(), ParseError> {
    let cplendmant = coupling_end_mantissa(state)?;
    let coupling_snr_offset = (((state.csnr_offset - 15) << 4) + state.cpl_fsnr_offset) << 2;
    if state.csnr_offset == 0 && state.cpl_fsnr_offset == 0 {
        state.coupling_allocation.clear_bap();
        return Ok(());
    }

    state.coupling_allocation.allocate(
        coupling_start_mantissa(state),
        cplendmant,
        state.cpl_fgain_code,
        coupling_snr_offset,
        state.bit_allocation_params,
        state.sample_rate_index,
        &state.coupling_delta_bit_allocation,
        state.cpl_fast_leak,
        state.cpl_slow_leak,
        aht,
    )
}

fn apply_standard_coupling(
    state: &BlockSyntaxState,
    channel: usize,
    coeffs: &mut [f32; 256],
    coupling_coeffs: &[f32; 256],
    dither_enabled: bool,
    dither_rng: &mut DitherRng,
) {
    let coupling_bap = state.coupling_allocation.bap();
    let coupling_shifts = state.coupling_allocation.shifts();
    let mut used_band = 0usize;
    for subband in 0..state.ncplsubnd {
        if subband != 0
            && !state
                .cpl_band_struct
                .get(state.cplbegf + subband)
                .copied()
                .unwrap_or(false)
        {
            used_band += 1;
        }
        let gain = state.coupling_coordinates[channel]
            .get(used_band)
            .copied()
            .unwrap_or_default();
        let offset = (state.cplbegf + subband) * 12 + 37;
        for bin in 0..12 {
            let index = bin + offset;
            coeffs[index] = if dither_enabled && coupling_bap[index] == 0 {
                dither_rng.next_dither(coupling_shifts[index]) * gain
            } else {
                coupling_coeffs[index] * gain
            };
        }
    }
}

fn read_spx(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    fullband_channels: usize,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    // ATSC A/52 Annex E E.2.3.1.24 / FFmpeg decode_band_structure: reset to
    // the default table unconditionally on block 0 so a disabled block 0 does
    // not leave a previous frame's custom table active for later blocks.
    if block == 0 {
        state.spx_band_struct = DEF_SPX_BNDSTRC;
    }
    let spx_strategy_updates = if block == 0 {
        true
    } else {
        reader.read_bit().ok_or(ParseError::ShortPacket)?
    };
    if spx_strategy_updates {
        if reader.read_bit().ok_or(ParseError::ShortPacket)? {
            state.spx_in_use = true;
            if channel_mode == 1 {
                for in_use in &mut state.chinspx {
                    *in_use = false;
                }
                if !state.chinspx.is_empty() {
                    state.chinspx[0] = true;
                }
            } else {
                for channel in 0..fullband_channels {
                    state.chinspx[channel] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
                }
            }
            let dst_start_code = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize;
            state.spxbegf = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as usize;
            let spxendf = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as usize;
            let mut begin_subbnd = state.spxbegf + 2;
            if begin_subbnd > 7 {
                begin_subbnd += begin_subbnd - 7;
            }
            let mut end_subbnd = spxendf + 5;
            if end_subbnd > 7 {
                end_subbnd += end_subbnd - 7;
            }
            // Both are hard errors: bailing out mid-syntax would desync every
            // field after the band structure (FFmpeg rejects them the same
            // way).
            if begin_subbnd >= end_subbnd {
                return Err(ParseError::InvalidHeader("spx-range"));
            }
            state.spx_begin_subbnd = begin_subbnd;
            state.spx_end_subbnd = end_subbnd;
            state.spx_dst_start_freq = dst_start_code * 12 + 25;
            state.spx_dst_end_freq = end_subbnd * 12 + 25;
            if state.spx_dst_start_freq >= begin_subbnd * 12 + 25 {
                return Err(ParseError::InvalidHeader("spx-copy-start"));
            }

            // Banding structure (FFmpeg decode_band_structure): optionally
            // overridden from the bitstream and persistent across the remaining
            // blocks of the frame.
            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                for subbnd in (begin_subbnd + 1)..end_subbnd {
                    let merged = reader.read_bit().ok_or(ParseError::ShortPacket)?;
                    let Some(slot) = state.spx_band_struct.get_mut(subbnd) else {
                        return Err(ParseError::InvalidHeader("spxbndstrc"));
                    };
                    *slot = merged;
                }
            }
            state.spx_band_sizes.clear();
            state.spx_band_sizes.push(12);
            for subbnd in (begin_subbnd + 1)..end_subbnd {
                if state.spx_band_struct.get(subbnd).copied().unwrap_or(false) {
                    if let Some(last) = state.spx_band_sizes.last_mut() {
                        *last += 12;
                    }
                } else {
                    state.spx_band_sizes.push(12);
                }
            }
            state.nspxbnds = state.spx_band_sizes.len();
        } else {
            state.clear_spx();
        }
    }

    if state.spx_in_use {
        for channel in 0..fullband_channels {
            if state.chinspx[channel] {
                let coordinates_present = if state.first_spx_coords[channel] {
                    state.first_spx_coords[channel] = false;
                    true
                } else {
                    reader.read_bit().ok_or(ParseError::ShortPacket)?
                };
                if coordinates_present {
                    // Field order per A/52 Annex E / FFmpeg spx_coordinates:
                    // spxblnd (5), mstrspxco (2), then per band spxcoexp (4) +
                    // spxcomant (2).
                    let spx_blend =
                        reader.read_bits(5).ok_or(ParseError::ShortPacket)? as f32 / 32.0;
                    let master = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize * 3;
                    while state.spx_signal_blend.len() <= channel {
                        state.spx_signal_blend.push(Vec::new());
                    }
                    while state.spx_noise_blend.len() <= channel {
                        state.spx_noise_blend.push(Vec::new());
                    }
                    let mut blends = std::mem::take(&mut state.spx_signal_blend[channel]);
                    blends.clear();
                    blends.reserve(state.nspxbnds);
                    let mut noise_blends = std::mem::take(&mut state.spx_noise_blend[channel]);
                    noise_blends.clear();
                    noise_blends.reserve(state.nspxbnds);
                    let mut bin = state.spx_begin_subbnd * 12 + 25;
                    for band in 0..state.nspxbnds {
                        let band_size = state.spx_band_sizes.get(band).copied().unwrap_or_default();
                        // ATSC A/52 Annex E signal and noise blending factors:
                        // sblend = sqrt(1 - nratio), nblend = sqrt(3 * nratio).
                        let nratio = ((bin + (band_size >> 1)) as f32
                            / state.spx_dst_end_freq.max(1) as f32
                            - spx_blend)
                            .clamp(0.0, 1.0);
                        let sblend = (1.0 - nratio).sqrt();
                        let nblend = (3.0 * nratio).sqrt();
                        bin += band_size;

                        let exponent = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as usize;
                        let mut mantissa =
                            reader.read_bits(2).ok_or(ParseError::ShortPacket)? as i32;
                        if exponent == 15 {
                            mantissa <<= 1;
                        } else {
                            mantissa += 4;
                        }
                        mantissa <<= 25 - exponent - master;
                        let spx_coord = mantissa as f32 / (1 << 23) as f32;
                        blends.push(sblend * spx_coord);
                        noise_blends.push(nblend * spx_coord);
                    }
                    state.spx_signal_blend[channel] = blends;
                    state.spx_noise_blend[channel] = noise_blends;
                }
            } else {
                state.first_spx_coords[channel] = true;
            }
        }
    }

    Ok(())
}

fn read_coupling_strategy(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    fullband_channels: usize,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    // ATSC A/52 Annex E E.2.3.1.48: omitting cplbndstrc on block 0 selects the
    // default coupling band structure table; reset unconditionally on block 0
    // so a disabled block 0 or channel-mode change cannot leak a prior frame's
    // custom table into later blocks.
    if block == 0 {
        state.cpl_band_struct = DEF_CPL_BNDSTRC;
    }
    if channel_mode <= 1 {
        state.clear_coupling();
        return Ok(());
    }

    if audio_frame.coupling_strategy_updates[block] {
        if audio_frame.coupling_in_use[block] {
            state.ecplinu = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            if channel_mode == 2 {
                for in_use in &mut state.chincpl {
                    *in_use = true;
                }
            } else {
                for channel in 0..fullband_channels {
                    state.chincpl[channel] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
                }
            }

            if state.ecplinu {
                // TODO: Walk enhanced coupling (`ecplinu`) instead of falling back to frame-scan.
                state.clear_coupling();
                return Ok(());
            }

            state.phsflginu = if channel_mode == 2 {
                reader.read_bit().ok_or(ParseError::ShortPacket)?
            } else {
                false
            };
            if channel_mode == 2 && !state.phsflginu {
                clear_stereo_coupling_phase_signs(state);
            }
            state.cplbegf = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as usize;
            state.cplendf = if !state.spx_in_use {
                reader.read_bits(4).ok_or(ParseError::ShortPacket)? as usize
            } else if state.spxbegf < 6 {
                state.spxbegf.saturating_sub(2)
            } else {
                state.spxbegf * 2 - 7
            };

            // Same range rule as legacy AC-3: coupled subbands span
            // [cplbegf, cplendf + 3), so only an empty range is invalid, and
            // continuing after clearing coupling would desync the remaining
            // block syntax.
            if state.cplbegf >= state.cplendf + 3 {
                return Err(ParseError::InvalidHeader("cpl-band-range"));
            }

            state.ncplsubnd = 3 + state.cplendf - state.cplbegf;
            state.ncplbnd = state.ncplsubnd;

            if reader.read_bit().ok_or(ParseError::ShortPacket)? {
                for band in 1..state.ncplsubnd {
                    let index = state.cplbegf + band;
                    let band_reuse = reader.read_bit().ok_or(ParseError::ShortPacket)?;
                    let Some(slot) = state.cpl_band_struct.get_mut(index) else {
                        return Err(ParseError::InvalidHeader("cplbndstrc"));
                    };
                    *slot = band_reuse;
                    if band_reuse {
                        state.ncplbnd -= 1;
                    }
                }
            } else {
                for band in 1..state.ncplsubnd {
                    let index = state.cplbegf + band;
                    if state.cpl_band_struct.get(index).copied().unwrap_or(false) {
                        state.ncplbnd -= 1;
                    }
                }
            }
        } else {
            state.clear_coupling();
        }
    }

    Ok(())
}

fn read_coupling_coordinates(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    fullband_channels: usize,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if !audio_frame.coupling_in_use[block] {
        return Ok(());
    }
    if state.ecplinu {
        // TODO: Walk enhanced coupling coordinates instead of falling back to frame-scan.
        state.clear_coupling();
        return Ok(());
    }

    let mut stereo_phase_flags_required = false;
    for channel in 0..fullband_channels {
        if state.chincpl[channel] {
            let coordinates_present = if state.first_cpl_coords[channel] {
                state.first_cpl_coords[channel] = false;
                true
            } else {
                reader.read_bit().ok_or(ParseError::ShortPacket)?
            };
            if coordinates_present {
                let master_coord = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as i32 * 3;
                for band in 0..state.ncplbnd {
                    let exponent = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
                    let mantissa = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
                    state.coupling_coordinates[channel][band] =
                        decode_coupling_coordinate(exponent, mantissa, master_coord);
                }
                stereo_phase_flags_required |= channel_mode == 2;
            }
        } else {
            state.first_cpl_coords[channel] = true;
        }
    }

    read_stereo_coupling_phase_flags(reader, channel_mode, stereo_phase_flags_required, state)?;

    Ok(())
}

fn read_legacy_ac3_coupling_coordinates(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    fullband_channels: usize,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if !audio_frame.coupling_in_use[block] {
        return Ok(());
    }

    let mut stereo_phase_flags_required = false;
    for channel in 0..fullband_channels {
        if state.chincpl[channel] {
            let coordinates_present = reader.read_bit().ok_or(ParseError::ShortPacket)?;
            if coordinates_present {
                let master_coord = reader.read_bits(2).ok_or(ParseError::ShortPacket)? as i32 * 3;
                for band in 0..state.ncplbnd {
                    let exponent = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
                    let mantissa = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
                    state.coupling_coordinates[channel][band] =
                        decode_coupling_coordinate(exponent, mantissa, master_coord);
                }
                stereo_phase_flags_required |= channel_mode == 2;
            }
        }
    }

    read_stereo_coupling_phase_flags(reader, channel_mode, stereo_phase_flags_required, state)?;

    Ok(())
}

fn clear_stereo_coupling_phase_signs(state: &mut BlockSyntaxState) {
    if let Some(right_coords) = state.coupling_coordinates.get_mut(1) {
        for coord in right_coords {
            *coord = coord.abs();
        }
    }
}

/// Consume the stereo coupling phase flags and apply them (A/52 §5.4.3.7).
///
/// In 2/0 mode with `phsflginu` set and at least one channel's coupling
/// coordinates present this block, the bitstream carries one `phsflg` bit per
/// coupling band. Each flag sets the absolute sign of the right channel's
/// (index 1) coupling coordinate for that band (`-magnitude` when set,
/// `+magnitude` when clear), so reused right-channel coordinates do not retain
/// or double-invert a prior block's sign when only the left channel refreshes
/// its coordinates (`cplcoe = [1, 0]`). The bits must be consumed even when no
/// inversion is applied, to keep the block bit-aligned.
fn read_stereo_coupling_phase_flags(
    reader: &mut BitReader<'_>,
    channel_mode: u8,
    stereo_phase_flags_required: bool,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if channel_mode != 2 || !state.phsflginu || !stereo_phase_flags_required {
        return Ok(());
    }
    for band in 0..state.ncplbnd {
        let invert = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        if let Some(coord) = state
            .coupling_coordinates
            .get_mut(1)
            .and_then(|c| c.get_mut(band))
        {
            let magnitude = coord.abs();
            *coord = if invert { -magnitude } else { magnitude };
        }
    }
    Ok(())
}

/// Stereo rematrixing strategy + band flags (A/52 §7.5.4), present only in 2/0
/// mode. Mirrors FFmpeg `ac3dec.c` decode_audio_block: legacy AC-3 carries a
/// `rematstr` bit every block; E-AC-3 omits it in block 0 (the flags are always
/// present there). When the strategy is absent in a later block the previous
/// bands/flags are reused; an absent strategy in block 0 means "no rematrixing".
fn read_rematrixing(
    reader: &mut BitReader<'_>,
    block: usize,
    channel_mode: u8,
    is_eac3: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if channel_mode != 2 {
        state.num_rematrixing_bands = 0;
        return Ok(());
    }
    let strategy = (is_eac3 && block == 0) || reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if strategy {
        let mut bands = REMATRIX_BAND_TAB.len() - 1; // 4
        let cpl_start_freq = state.cplbegf * 12 + 37;
        if audio_frame.coupling_in_use[block] && cpl_start_freq <= 61 {
            bands -= 1 + usize::from(cpl_start_freq == 37);
        } else if state.spx_in_use && state.spx_begin_subbnd * 12 + 25 <= 61 {
            bands -= 1;
        }
        state.num_rematrixing_bands = bands;
        for band in 0..bands {
            state.rematrixing_flags[band] = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        }
    } else if block == 0 {
        state.num_rematrixing_bands = 0;
    }
    Ok(())
}

fn read_exponents(
    reader: &mut BitReader<'_>,
    block: usize,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<BlockAllocationInfo, ParseError> {
    for channel in 0..fullband_channels {
        if audio_frame.channel_exponent_strategy[block][channel] != ExpStrategy::Reuse
            && !state.chincpl[channel]
            && !state.chinspx[channel]
        {
            state.chbwcod[channel] = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as u8;
        }
    }

    let cplstrtmant = 37 + 12 * state.cplbegf;
    let cplendmant = 37 + 12 * (state.cplendf + 3);
    if audio_frame.coupling_in_use[block] {
        if state.ecplinu {
            // TODO: Derive exponent group sizes for enhanced coupling instead of falling back.
            state.clear_coupling();
            return Ok(BlockAllocationInfo::new(
                &[0; MAX_FULLBAND_CHANNELS][..fullband_channels],
            ));
        }
        if let Some(strategy) = audio_frame.coupling_exponent_strategy[block] {
            // Reuse means no exponent payload at all — neither the absolute
            // exponent nor any grouped data. Per FFmpeg ac3dec.c:1109, the
            // absexp + decode_exponents call is gated on `strategy != REUSE`.
            if strategy != ExpStrategy::Reuse {
                // Coupling uses (end - start) / (3 << (strategy - 1)) per FFmpeg
                // ac3dec.c:1086, which differs from the fullband formula on D15
                // (no `+ group_size - 4` adjust).
                let cpl_range = cplendmant.saturating_sub(cplstrtmant);
                let group_size = match strategy {
                    ExpStrategy::Reuse => 0,
                    ExpStrategy::D15 => 3,
                    ExpStrategy::D25 => 6,
                    ExpStrategy::D45 => 12,
                };
                let ncplgrps = if group_size == 0 {
                    0
                } else {
                    cpl_range / group_size
                };
                state.coupling_allocation.read_coupling_exponents(
                    reader,
                    strategy,
                    cplstrtmant,
                    cplendmant,
                    ncplgrps,
                )?;
            }
        }
    }

    for channel in 0..fullband_channels {
        // Per FFmpeg ac3dec.c "channel bandwidth": the end mantissa is chosen
        // from this channel's own coupling / SPX flags, and is only refreshed
        // when the channel transmits new exponents — a `Reuse` block keeps the
        // previous block's value. Deriving it from the frame-wide `spx_in_use`
        // instead of the per-channel `chinspx` made every non-SPX channel in an
        // SPX frame read its exponent groups against the wrong end mantissa
        // (the 6-bit chbwcod was parsed and then discarded), desyncing the
        // block.
        if audio_frame.channel_exponent_strategy[block][channel] == ExpStrategy::Reuse {
            continue;
        }

        let endmant = if state.ecplinu {
            // TODO: Derive `endmant` for enhanced coupling instead of falling back.
            state.spx_begin_subbnd * 12 + 25
        } else if state.chincpl[channel] {
            cplstrtmant
        } else if state.chinspx[channel] {
            state.spx_begin_subbnd * 12 + 25
        } else {
            if state.chbwcod[channel] > 60 {
                return Err(ParseError::InvalidHeader("chbwcod"));
            }
            (state.chbwcod[channel] as usize + 12) * 3 + 37
        };

        state.channel_end_mantissas[channel] = endmant;
        let group_count = grouped_exponent_count(
            endmant,
            audio_frame.channel_exponent_strategy[block][channel],
        )?;
        state.channel_allocations[channel].read_channel_exponents(
            reader,
            audio_frame.channel_exponent_strategy[block][channel],
            group_count,
            endmant,
        )?;
    }
    let allocation = BlockAllocationInfo::new(&state.channel_end_mantissas);

    if lfe_on
        && audio_frame
            .lfe_exponent_strategy
            .get(block)
            .copied()
            .unwrap_or(false)
    {
        if let Some(lfe_allocation) = state.lfe_allocation.as_mut() {
            lfe_allocation.read_lfe_exponents(reader)?;
        }
    }

    Ok(allocation)
}

fn read_bit_allocation_params(
    reader: &mut BitReader<'_>,
    block: usize,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if audio_frame.bit_allocation_mode_enabled {
        if reader.read_bit().ok_or(ParseError::ShortPacket)? {
            state.bit_allocation_params = BitAllocationParams {
                slow_decay_code: reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize,
                fast_decay_code: reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize,
                slow_gain_code: reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize,
                db_per_bit_code: reader.read_bits(2).ok_or(ParseError::ShortPacket)? as usize,
                floor_code: reader.read_bits(3).ok_or(ParseError::ShortPacket)? as usize,
            };
        }
    } else if block == 0 {
        // Per FFmpeg eac3dec.c:387-394 — when bit_allocation_syntax is disabled at
        // frame level, set default bit-allocation parameters ONCE per frame using
        // specific table indices (NOT the zero default).
        state.bit_allocation_params = BitAllocationParams {
            slow_decay_code: 2,
            fast_decay_code: 1,
            slow_gain_code: 1,
            db_per_bit_code: 2,
            floor_code: 7,
        };
    }
    Ok(())
}

fn read_snr_offsets(
    reader: &mut BitReader<'_>,
    block: usize,
    frame_type: FrameType,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if matches!(frame_type, FrameType::LegacyAc3) {
        if !reader.read_bit().ok_or(ParseError::ShortPacket)? {
            return Ok(());
        }
        state.csnr_offset = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as i32;
        if audio_frame.coupling_in_use[block] {
            state.cpl_fsnr_offset = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            state.cpl_fgain_code = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
        for channel in 0..fullband_channels {
            state.channel_fsnr_offsets[channel] =
                reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            state.channel_fgain_codes[channel] =
                reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
        if lfe_on {
            state.lfe_fsnr_offset = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            state.lfe_fgain_code = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
        return Ok(());
    }

    if audio_frame.snr_offset_strategy == 0 {
        state.csnr_offset = audio_frame.frame_csnr_offset.unwrap_or_default() as i32;
        let fsnr = audio_frame.frame_fsnr_offset.unwrap_or_default() as i32;
        state.cpl_fsnr_offset = fsnr;
        for offset in &mut state.channel_fsnr_offsets {
            *offset = fsnr;
        }
        if lfe_on {
            state.lfe_fsnr_offset = fsnr;
        }
        return Ok(());
    }

    // E-AC-3 transmits per-block SNR offsets only in block 0, behind a
    // presence flag; later blocks carry nothing and keep block 0's values
    // (FFmpeg ac3dec.c: `if (!s->eac3 || !blk)`).
    if block != 0 {
        return Ok(());
    }
    if !reader.read_bit().ok_or(ParseError::ShortPacket)? {
        return Ok(());
    }

    state.csnr_offset = reader.read_bits(6).ok_or(ParseError::ShortPacket)? as i32;
    match audio_frame.snr_offset_strategy {
        1 => {
            let block_fsnr = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            state.cpl_fsnr_offset = block_fsnr;
            for offset in &mut state.channel_fsnr_offsets {
                *offset = block_fsnr;
            }
            if lfe_on {
                state.lfe_fsnr_offset = block_fsnr;
            }
        }
        2 => {
            if audio_frame.coupling_in_use[block] {
                state.cpl_fsnr_offset = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            }
            for channel in 0..fullband_channels {
                state.channel_fsnr_offsets[channel] =
                    reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            }
            if lfe_on {
                state.lfe_fsnr_offset = reader.read_bits(4).ok_or(ParseError::ShortPacket)? as i32;
            }
        }
        _ => {}
    }
    Ok(())
}

fn read_frame_gain_codes(
    reader: &mut BitReader<'_>,
    block: usize,
    fullband_channels: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    let frame_gain_present = audio_frame.frame_gain_syntax_enabled
        && reader.read_bit().ok_or(ParseError::ShortPacket)?;
    if frame_gain_present {
        if audio_frame.coupling_in_use[block] {
            state.cpl_fgain_code = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
        for channel in 0..fullband_channels {
            state.channel_fgain_codes[channel] =
                reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
        if lfe_on {
            state.lfe_fgain_code = reader.read_bits(3).ok_or(ParseError::ShortPacket)? as u8;
        }
    } else if block == 0 {
        // Per FFmpeg ac3dec.c:1162 — for E-AC-3 with no per-block fast-gain flag,
        // reset to default ONLY on block 0. Subsequent blocks keep the previous
        // fgain values to allow them to persist across the frame.
        state.cpl_fgain_code = 4;
        for fgain in &mut state.channel_fgain_codes {
            *fgain = 4;
        }
        if lfe_on {
            state.lfe_fgain_code = 4;
        }
    }
    Ok(())
}

fn read_delta_bit_allocation(
    reader: &mut BitReader<'_>,
    block: usize,
    fullband_channels: usize,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
) -> Result<(), ParseError> {
    if !audio_frame.delta_bit_allocation_enabled
        || !reader.read_bit().ok_or(ParseError::ShortPacket)?
    {
        return Ok(());
    }

    let coupling_mode = if audio_frame.coupling_in_use[block] {
        let mode = DeltaBitAllocationMode::from_bits(
            reader.read_bits(2).ok_or(ParseError::ShortPacket)? as u8,
        )?;
        state.coupling_delta_bit_allocation.mode = mode;
        Some(mode)
    } else {
        None
    };

    for channel in 0..fullband_channels {
        state.channel_delta_bit_allocation[channel].mode = DeltaBitAllocationMode::from_bits(
            reader.read_bits(2).ok_or(ParseError::ShortPacket)? as u8,
        )?;
    }

    if coupling_mode == Some(DeltaBitAllocationMode::NewInfoFollows) {
        state.coupling_delta_bit_allocation.read_segments(reader)?;
    }
    for channel in 0..fullband_channels {
        if state.channel_delta_bit_allocation[channel].mode
            == DeltaBitAllocationMode::NewInfoFollows
        {
            state.channel_delta_bit_allocation[channel].read_segments(reader)?;
        }
    }
    Ok(())
}

fn consume_block_mantissas(
    reader: &mut BitReader<'_>,
    block: usize,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
    allocation: &BlockAllocationInfo,
) -> Result<(), ParseError> {
    if state.spx_in_use {
        // SPX channels only carry mantissas for the baseband portion (up to
        // spx_begin_subbnd * 12 + 25). count_mantissa_bits already uses the
        // truncated end_mantissa from read_exponents, so the bit accounting is
        // correct. The extension bands are filled by the SPX synthesis pass
        // during actual decode and don't consume mantissa bits here.
    }

    let mut mantissa_groups = MantissaGroupState::new_block();
    let mut total_mantissa_bits = 0usize;
    let first_coupled_channel = if audio_frame.coupling_in_use[block] {
        if !audio_frame.coupling_uses_aht {
            allocate_coupling_channel(state, false)?;
        } else if block == 0 {
            allocate_coupling_channel(state, true)?;
        }
        state.chincpl.iter().position(|in_use| *in_use)
    } else {
        None
    };
    for (channel, &end_mantissa) in allocation.channel_end_mantissas().iter().enumerate() {
        if end_mantissa > 256 {
            return Err(ParseError::InvalidHeader("mantissa-range"));
        }

        let uses_aht = audio_frame
            .channel_uses_aht
            .get(channel)
            .copied()
            .unwrap_or(false);
        let channel_snr_offset =
            (((state.csnr_offset - 15) << 4) + state.channel_fsnr_offsets[channel]) << 2;
        if (!uses_aht || block == 0)
            && state.csnr_offset == 0
            && state.channel_fsnr_offsets[channel] == 0
        {
            state.channel_allocations[channel].clear_bap();
        } else if !uses_aht || block == 0 {
            state.channel_allocations[channel].allocate(
                0,
                end_mantissa,
                state.channel_fgain_codes[channel],
                channel_snr_offset,
                state.bit_allocation_params,
                state.sample_rate_index,
                &state.channel_delta_bit_allocation[channel],
                0,
                0,
                uses_aht,
            )?;
        }

        if uses_aht {
            // AHT payloads have data-dependent length (GAQ escape codes), so
            // the walker decodes them for real instead of counting bits.
            let start_pos = reader.position();
            if block == 0 {
                state.channel_allocations[channel].decode_aht_mantissas(
                    reader,
                    0,
                    end_mantissa,
                    &mut state.aht_channel_pre_mantissas[channel],
                )?;
            }
            let mantissa_bits = reader.position() - start_pos;
            total_mantissa_bits += mantissa_bits;
            emit_aux_debug(format_args!(
                "block={block} ch={channel} endmant={end_mantissa} aht=1 mantissa_bits={mantissa_bits}",
            ));
        } else {
            let mantissa_bits = state.channel_allocations[channel].count_mantissa_bits(
                0,
                end_mantissa,
                &mut mantissa_groups,
            );
            total_mantissa_bits += mantissa_bits;
            emit_aux_debug(format_args!(
                "block={block} ch={channel} endmant={end_mantissa} csnr={} fsnr={} fgain={} mantissa_bits={mantissa_bits}",
                state.csnr_offset,
                state.channel_fsnr_offsets[channel],
                state.channel_fgain_codes[channel],
            ));
            reader
                .skip_bits(mantissa_bits)
                .ok_or(ParseError::ShortPacket)?;
        }

        if first_coupled_channel == Some(channel) {
            let cpl_start = coupling_start_mantissa(state);
            let cpl_end = coupling_end_mantissa(state)?;
            if audio_frame.coupling_uses_aht {
                let start_pos = reader.position();
                if block == 0 {
                    state.coupling_allocation.decode_aht_mantissas(
                        reader,
                        cpl_start,
                        cpl_end,
                        &mut state.aht_coupling_pre_mantissas,
                    )?;
                }
                let coupling_bits = reader.position() - start_pos;
                total_mantissa_bits += coupling_bits;
                emit_aux_debug(format_args!(
                    "block={block} cpl startmant={cpl_start} endmant={cpl_end} aht=1 mantissa_bits={coupling_bits}",
                ));
            } else {
                let coupling_bits = state.coupling_allocation.count_mantissa_bits(
                    cpl_start,
                    cpl_end,
                    &mut mantissa_groups,
                );
                total_mantissa_bits += coupling_bits;
                emit_aux_debug(format_args!(
                    "block={block} cpl startmant={cpl_start} endmant={cpl_end} csnr={} fsnr={} fgain={} mantissa_bits={coupling_bits}",
                    state.csnr_offset, state.cpl_fsnr_offset, state.cpl_fgain_code,
                ));
                reader
                    .skip_bits(coupling_bits)
                    .ok_or(ParseError::ShortPacket)?;
            }
        }
    }

    if lfe_on {
        if let Some(lfe_allocation) = state.lfe_allocation.as_mut() {
            let uses_aht = audio_frame.lfe_uses_aht;
            let lfe_snr_offset = (((state.csnr_offset - 15) << 4) + state.lfe_fsnr_offset) << 2;
            if (!uses_aht || block == 0) && state.csnr_offset == 0 && state.lfe_fsnr_offset == 0 {
                lfe_allocation.clear_bap();
            } else if !uses_aht || block == 0 {
                lfe_allocation.allocate(
                    0,
                    LFE_END_MANTISSA,
                    state.lfe_fgain_code,
                    lfe_snr_offset,
                    state.bit_allocation_params,
                    state.sample_rate_index,
                    &DeltaBitAllocationState::default(),
                    0,
                    0,
                    uses_aht,
                )?;
            }
            if uses_aht {
                let start_pos = reader.position();
                if block == 0 {
                    lfe_allocation.decode_aht_mantissas(
                        reader,
                        0,
                        LFE_END_MANTISSA,
                        &mut state.aht_lfe_pre_mantissas,
                    )?;
                }
                let mantissa_bits = reader.position() - start_pos;
                total_mantissa_bits += mantissa_bits;
                emit_aux_debug(format_args!(
                    "block={block} lfe endmant={} aht=1 mantissa_bits={mantissa_bits}",
                    LFE_END_MANTISSA,
                ));
            } else {
                let mantissa_bits =
                    lfe_allocation.count_mantissa_bits(0, LFE_END_MANTISSA, &mut mantissa_groups);
                total_mantissa_bits += mantissa_bits;
                emit_aux_debug(format_args!(
                    "block={block} lfe endmant={} csnr={} fsnr={} fgain={} mantissa_bits={mantissa_bits}",
                    LFE_END_MANTISSA,
                    state.csnr_offset,
                    state.lfe_fsnr_offset,
                    state.lfe_fgain_code,
                ));
                reader
                    .skip_bits(mantissa_bits)
                    .ok_or(ParseError::ShortPacket)?;
            }
        }
    }

    emit_aux_debug(format_args!(
        "block={block} total_mantissa_bits={total_mantissa_bits}"
    ));

    Ok(())
}

#[cfg(test)]
pub(crate) fn decode_core_pcm_frame_with_state(
    frame: &[u8],
    info: &AccessUnitInfo,
    state: &mut CoreDecodeState,
) -> Result<CorePcmFrame, ParseError> {
    let mut pcm = CorePcmFrame::empty();
    decode_core_pcm_frame_with_state_into(frame, info, state, &mut pcm, None)?;
    Ok(pcm)
}

pub(crate) fn decode_legacy_ac3_core_pcm_frame_with_state(
    frame: &[u8],
    info: &mut AccessUnitInfo,
    state: &mut CoreDecodeState,
) -> Result<CorePcmFrame, ParseError> {
    let mut pcm = CorePcmFrame::empty();
    let mut side = BlockSideInfo {
        block_drc: Vec::with_capacity(info.num_blocks as usize),
        skip_fields: Vec::new(),
    };
    decode_core_pcm_frame_with_state_into(frame, info, state, &mut pcm, Some(&mut side))?;
    info.block_drc = side.block_drc;
    info.skip_fields = side.skip_fields;
    Ok(pcm)
}

/// What the inspection walk reads out of the audio blocks, recorded by a
/// decode that goes through the same syntax anyway.
#[derive(Debug, Default)]
struct BlockSideInfo {
    block_drc: Vec<BlockDrcInfo>,
    skip_fields: Vec<SkipFieldInfo>,
}

/// Decode one E-AC-3 access unit and describe it, reading its audio blocks
/// once.
///
/// [`inspect_access_unit_with_metadata_state`] walks every block - exponents,
/// bit allocation, mantissa bit counts - to find the skip fields that carry
/// the EMDF (and the per-block DRC words), and a decode then reads the same
/// blocks again. Here the decode records both on its way through, so the
/// result is the inspection's `AccessUnitInfo` plus the PCM for one pass over
/// the blocks instead of two.
///
/// Frames the decode does not walk the way the inspection does - a single
/// block or block start offsets (the inspection reads each block from its
/// declared start), or a buffer that is not exactly one frame (the inspection
/// reports its errors first) - take the two-pass path, which is what this
/// replaces and so gives the same result by construction.
pub(crate) fn decode_access_unit_with_metadata_state(
    data: &[u8],
    metadata_state: &mut MetadataParseState,
    aux_state: &mut AuxDataDecodeState,
    core_state: &mut CoreDecodeState,
    pcm: &mut CorePcmFrame,
) -> Result<AccessUnitInfo, ParseError> {
    let prefix = parse_access_unit_prefix(data)?;
    if data.len() != prefix.info.frame_size
        || prefix.info.num_blocks == 1
        || prefix.block_start_bit_offsets.is_some()
    {
        let info = inspect_access_unit_with_metadata_state(data, metadata_state, Some(aux_state))?;
        check_access_unit_size(data, &info)?;
        decode_core_pcm_frame_with_state_into(data, &info, core_state, pcm, None)?;
        return Ok(info);
    }

    let AccessUnitPrefix {
        frame,
        mut info,
        trailing_aux_data,
        ..
    } = prefix;
    let mut side = BlockSideInfo {
        block_drc: Vec::with_capacity(info.num_blocks as usize),
        skip_fields: Vec::new(),
    };
    decode_core_pcm_frame_with_state_into(frame, &info, core_state, pcm, Some(&mut side))?;
    info.aux_parse_status = if info.audio_frame.skip_field_syntax_enabled {
        AuxParseStatus::Extracted
    } else {
        AuxParseStatus::Disabled
    };
    info.block_drc = side.block_drc;
    info.skip_fields = side.skip_fields;
    finish_access_unit_info(&mut info, frame, trailing_aux_data, metadata_state);
    Ok(info)
}

/// The decoders take exactly one syncframe per access unit.
pub(crate) fn check_access_unit_size(
    access_unit: &[u8],
    info: &AccessUnitInfo,
) -> Result<(), ParseError> {
    if access_unit.len() < info.frame_size {
        return Err(ParseError::TruncatedFrame {
            expected: info.frame_size,
            available: access_unit.len(),
        });
    }
    if access_unit.len() != info.frame_size {
        return Err(ParseError::TrailingData {
            expected: info.frame_size,
            provided: access_unit.len(),
        });
    }
    Ok(())
}

fn decode_core_pcm_frame_with_state_into(
    frame: &[u8],
    info: &AccessUnitInfo,
    state: &mut CoreDecodeState,
    pcm: &mut CorePcmFrame,
    mut side: Option<&mut BlockSideInfo>,
) -> Result<(), ParseError> {
    // Dependent substreams are decoded here too (4 coded channels for a 7.1
    // extension); the caller remaps them to their real speaker positions via the
    // `dependent_channel_map` and merges them with the independent/AC-3 core.
    let sample_rate_index =
        sample_rate_index(info.sample_rate).ok_or(ParseError::InvalidHeader("sample-rate"))?;
    let trailing_aux = extract_trailing_aux_data(frame);
    let mut reader = BitReader::with_offset(frame, info.audio_frame.block_payload_start_bit_offset);
    reader.set_limit_bits(trailing_aux.start_bit_offset);

    let fullband_order = fullband_channel_order(info.channel_mode)?;
    if fullband_order.len() != info.fullband_channels as usize {
        return Err(ParseError::InvalidHeader("channel-mode"));
    }

    let frame_samples = info.num_blocks as usize * 256;
    pcm.sample_rate = info.sample_rate;
    pcm.fullband_channel_order.clear();
    pcm.fullband_channel_order.extend_from_slice(fullband_order);
    prepare_core_channel_storage(
        &mut pcm.fullband_channels,
        info.fullband_channels as usize,
        frame_samples,
    );
    prepare_lfe_channel_storage(&mut pcm.lfe_channel, info.lfe_on, frame_samples);
    state.reconfigure(
        info.channel_mode,
        info.fullband_channels as usize,
        info.lfe_on,
        sample_rate_index,
    );
    let CoreDecodeState {
        block_syntax,
        imdct,
        lfe_imdct,
        dither_rng,
        audio_frame,
        ..
    } = state;
    let block_syntax = block_syntax
        .as_mut()
        .ok_or(ParseError::InvalidHeader("core-decode-state"))?;

    // Per FFmpeg eac3dec.c:507-511 — at the end of `eac3_decode_audio_frame_header`
    // (i.e. once per access unit, before the block loop) reset the "first time
    // we see this state in the frame" flags so the first block of every frame
    // forces a fresh read of coupling coordinates / leak / SPX coordinates.
    // Without this reset, after the first frame harletty starts reading 1-bit
    // presence flags that FFmpeg unconditionally skips on block 0, accumulating
    // a per-frame bit drift that re-introduces parser desync in stateful
    // streaming decode (the live PipeWire chain) even when fresh per-frame
    // decoding in tests passes.
    block_syntax.reset_for_new_frame();

    let audio_frame = match audio_frame {
        Some(audio_frame) => {
            audio_frame.copy_from(&info.audio_frame);
            audio_frame
        }
        None => audio_frame.insert(info.audio_frame.clone()),
    };
    for block in 0..info.num_blocks as usize {
        decode_block_core_pcm(
            &mut reader,
            block,
            info,
            audio_frame,
            block_syntax,
            imdct,
            lfe_imdct.as_mut(),
            dither_rng,
            &mut pcm.fullband_channels,
            pcm.lfe_channel.as_mut(),
            side.as_deref_mut(),
        )?;
    }

    Ok(())
}

fn prepare_core_channel_storage(channels: &mut Vec<Vec<f32>>, count: usize, samples: usize) {
    channels.resize_with(count, Vec::new);
    if channels.len() > count {
        channels.truncate(count);
    }
    for channel in channels.iter_mut() {
        if channel.len() != samples {
            channel.resize(samples, 0.0);
        }
    }
}

fn prepare_lfe_channel_storage(channel: &mut Option<Vec<f32>>, enabled: bool, samples: usize) {
    if enabled {
        let storage = channel.get_or_insert_with(Vec::new);
        if storage.len() != samples {
            storage.resize(samples, 0.0);
        }
    } else {
        *channel = None;
    }
}

/// Bitstream order of the fullband channels for an AC-3 / E-AC-3 `acmod`
/// (ATSC A/52 Table 5.8). This is the order `CorePcmFrame::fullband_channel_order`
/// reports, so a host that has to fabricate a frame for one it could not decode
/// (silence substitution) can label it exactly like the decoded neighbours.
pub fn fullband_channel_order(channel_mode: u8) -> Result<&'static [BedChannel], ParseError> {
    match channel_mode {
        0 => Ok(&[BedChannel::Center, BedChannel::Center]),
        1 => Ok(&[BedChannel::Center]),
        2 => Ok(&[BedChannel::FrontLeft, BedChannel::FrontRight]),
        3 => Ok(&[
            BedChannel::FrontLeft,
            BedChannel::Center,
            BedChannel::FrontRight,
        ]),
        4 => Ok(&[
            BedChannel::FrontLeft,
            BedChannel::FrontRight,
            BedChannel::RearCenter,
        ]),
        5 => Ok(&[
            BedChannel::FrontLeft,
            BedChannel::Center,
            BedChannel::FrontRight,
            BedChannel::RearCenter,
        ]),
        6 => Ok(&[
            BedChannel::FrontLeft,
            BedChannel::FrontRight,
            BedChannel::SurroundLeft,
            BedChannel::SurroundRight,
        ]),
        7 => Ok(&[
            BedChannel::FrontLeft,
            BedChannel::Center,
            BedChannel::FrontRight,
            BedChannel::SurroundLeft,
            BedChannel::SurroundRight,
        ]),
        _ => Err(ParseError::InvalidHeader("channel-mode")),
    }
}

fn bittrace_enabled() -> bool {
    use std::sync::OnceLock;
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| std::env::var_os("HARLETTY_EAC3_BITTRACE").is_some())
}

#[inline]
fn bittrace(tag: &str, block: usize, pos: usize) {
    if bittrace_enabled() {
        eprintln!("BITTRACE\tblk={block}\ttag={tag}\tbit_pos={pos}");
    }
}

#[inline]
pub(crate) fn bittrace_ch(tag: &str, block: usize, ch: i32, pos: usize) {
    if bittrace_enabled() {
        eprintln!("BITTRACE\tblk={block}\tch={ch}\ttag={tag}\tbit_pos={pos}");
    }
}

fn decode_block_core_pcm(
    reader: &mut BitReader<'_>,
    block: usize,
    info: &AccessUnitInfo,
    audio_frame: &mut AudioFrameInfo,
    state: &mut BlockSyntaxState,
    imdct: &mut [ImdctState],
    lfe_imdct: Option<&mut ImdctState>,
    dither_rng: &mut DitherRng,
    fullband_channels: &mut [Vec<f32>],
    lfe_channel: Option<&mut Vec<f32>>,
    mut side: Option<&mut BlockSideInfo>,
) -> Result<(), ParseError> {
    let fullband_count = info.fullband_channels as usize;
    let mut block_switch_flags = [false; MAX_FULLBAND_CHANNELS];
    let block_switch = &mut block_switch_flags[..fullband_count];
    // Per ATSC A/52 Annex E §E.2.3.1.24, when dithflage == 0 dithering is
    // enabled for all fullband channels.
    let mut dither_flags = [true; MAX_FULLBAND_CHANNELS];
    let dither = &mut dither_flags[..fullband_count];

    bittrace("audblk_start", block, reader.position());

    if audio_frame.block_switching_enabled {
        for flag in block_switch.iter_mut() {
            *flag = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        }
    }
    if audio_frame.dithering_enabled {
        for flag in dither.iter_mut() {
            *flag = reader.read_bit().ok_or(ParseError::ShortPacket)?;
        }
    }

    let mut drc_info = BlockDrcInfo::default();
    for program in 0..if info.channel_mode == 0 { 2 } else { 1 } {
        drc_info.dynamic_range_exists[program] =
            reader.read_bit().ok_or(ParseError::ShortPacket)?;
        if drc_info.dynamic_range_exists[program] {
            drc_info.dynamic_range_word[program] =
                reader.read_bits(8).ok_or(ParseError::ShortPacket)? as u8;
        }
    }
    if let Some(side) = side.as_deref_mut() {
        side.block_drc.push(drc_info);
    }
    bittrace("after_dynrng", block, reader.position());

    if matches!(info.frame_type, FrameType::LegacyAc3) {
        read_legacy_ac3_coupling_strategy(
            reader,
            block,
            info.channel_mode,
            fullband_count,
            audio_frame,
            state,
        )?;
        bittrace("after_cpl_strategy", block, reader.position());
        read_legacy_ac3_coupling_coordinates(
            reader,
            block,
            info.channel_mode,
            fullband_count,
            audio_frame,
            state,
        )?;
        bittrace("after_cpl_coords", block, reader.position());
        read_rematrixing(reader, block, info.channel_mode, false, audio_frame, state)?;
        bittrace("after_rematrixing", block, reader.position());
        read_legacy_ac3_exponent_strategies(
            reader,
            block,
            fullband_count,
            info.lfe_on,
            audio_frame,
        )?;
    } else {
        read_spx(reader, block, info.channel_mode, fullband_count, state)?;
        bittrace("after_spx", block, reader.position());
        read_coupling_strategy(
            reader,
            block,
            info.channel_mode,
            fullband_count,
            audio_frame,
            state,
        )?;
        bittrace("after_cpl_strategy", block, reader.position());
        read_coupling_coordinates(
            reader,
            block,
            info.channel_mode,
            fullband_count,
            audio_frame,
            state,
        )?;
        bittrace("after_cpl_coords", block, reader.position());
        read_rematrixing(reader, block, info.channel_mode, true, audio_frame, state)?;
        bittrace("after_rematrixing", block, reader.position());
    }

    let allocation = read_exponents(
        reader,
        block,
        fullband_count,
        info.lfe_on,
        audio_frame,
        state,
    )?;
    bittrace("after_exponents", block, reader.position());
    read_bit_allocation_params(reader, block, audio_frame, state)?;
    bittrace("after_bit_alloc", block, reader.position());
    read_snr_offsets(
        reader,
        block,
        info.frame_type,
        fullband_count,
        info.lfe_on,
        audio_frame,
        state,
    )?;
    bittrace("after_snr", block, reader.position());
    if !matches!(info.frame_type, FrameType::LegacyAc3) {
        read_frame_gain_codes(
            reader,
            block,
            fullband_count,
            info.lfe_on,
            audio_frame,
            state,
        )?;
        bittrace("after_fast_gain", block, reader.position());
    }

    if info.frame_type == FrameType::Independent
        && reader.read_bit().ok_or(ParseError::ShortPacket)?
    {
        reader.skip_bits(10).ok_or(ParseError::ShortPacket)?;
    }
    bittrace("after_convsnr", block, reader.position());

    if matches!(info.frame_type, FrameType::LegacyAc3) {
        read_legacy_ac3_coupling_leak_info(reader, audio_frame.coupling_in_use[block], state)?;
    } else {
        read_coupling_leak_info(reader, audio_frame.coupling_in_use[block], state)?;
    }
    bittrace("after_cpl_leak", block, reader.position());

    read_delta_bit_allocation(reader, block, fullband_count, audio_frame, state)?;
    bittrace("after_dba", block, reader.position());

    if audio_frame.skip_field_syntax_enabled && reader.read_bit().ok_or(ParseError::ShortPacket)? {
        let skip_length = reader.read_bits(9).ok_or(ParseError::ShortPacket)? as usize;
        if let Some(side) = side {
            let bit_offset = reader.position();
            let bytes = reader
                .read_bytes(skip_length)
                .ok_or(ParseError::ShortPacket)?;
            side.skip_fields.push(SkipFieldInfo {
                block_index: Some(block),
                bit_offset,
                bytes,
            });
        } else {
            reader
                .skip_bits(skip_length * 8)
                .ok_or(ParseError::ShortPacket)?;
        }
    }
    bittrace("after_skip", block, reader.position());

    let block_offset = block * 256;
    decode_block_pcm_mantissas(
        reader,
        block,
        block_offset,
        info.channel_mode,
        info.lfe_on,
        audio_frame,
        state,
        &allocation,
        block_switch,
        dither,
        dither_rng,
        imdct,
        lfe_imdct,
        fullband_channels,
        lfe_channel,
    )?;
    bittrace("audblk_end", block, reader.position());
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn decode_block_pcm_mantissas(
    reader: &mut BitReader<'_>,
    block: usize,
    block_offset: usize,
    channel_mode: u8,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
    allocation: &BlockAllocationInfo,
    block_switch: &[bool],
    dither: &[bool],
    dither_rng: &mut DitherRng,
    imdct: &mut [ImdctState],
    lfe_imdct: Option<&mut ImdctState>,
    fullband_channels: &mut [Vec<f32>],
    lfe_channel: Option<&mut Vec<f32>>,
) -> Result<(), ParseError> {
    // The coefficient buffers leave the state for the block, so a channel's
    // decoder (a borrow of the state) can write them; back on every exit.
    let mut coefficients = state.coefficients.take();
    let decoded = decode_block_pcm_mantissas_into(
        reader,
        block,
        block_offset,
        channel_mode,
        lfe_on,
        audio_frame,
        state,
        allocation,
        block_switch,
        dither,
        dither_rng,
        imdct,
        lfe_imdct,
        fullband_channels,
        lfe_channel,
        &mut coefficients,
    );
    state.coefficients.put_back(coefficients);
    decoded
}

#[allow(clippy::too_many_arguments)]
fn decode_block_pcm_mantissas_into(
    reader: &mut BitReader<'_>,
    block: usize,
    block_offset: usize,
    channel_mode: u8,
    lfe_on: bool,
    audio_frame: &AudioFrameInfo,
    state: &mut BlockSyntaxState,
    allocation: &BlockAllocationInfo,
    block_switch: &[bool],
    dither: &[bool],
    dither_rng: &mut DitherRng,
    imdct: &mut [ImdctState],
    lfe_imdct: Option<&mut ImdctState>,
    fullband_channels: &mut [Vec<f32>],
    lfe_channel: Option<&mut Vec<f32>>,
    coefficients: &mut BlockCoefficients,
) -> Result<(), ParseError> {
    let mut mantissa_state = MantissaDecodeState::new_block();
    let BlockCoefficients {
        channel: channel_coeffs,
        coupling: coupling_coeffs,
    } = coefficients;
    let first_coupled_channel = if state.chincpl.iter().any(|in_use| *in_use) {
        // AHT channels transmit their whole frame in block 0, so their bit
        // allocation is computed once there (with the high-efficiency bap
        // table) and left untouched afterwards.
        if !audio_frame.coupling_uses_aht {
            allocate_coupling_channel(state, false)?;
        } else if block == 0 {
            allocate_coupling_channel(state, true)?;
        }
        state.chincpl.iter().position(|in_use| *in_use)
    } else {
        None
    };

    // Stereo rematrixing mixes the two channels' coefficients before the IMDCT,
    // so in 2/0 mode (acmod == 2, two fullband channels) the per-channel
    // transforms are deferred: decode both channels' coeffs into their own
    // buffer, rematrix, then IMDCT. Other modes (including 1+1 dual mono,
    // acmod == 0) IMDCT each channel immediately, all from the first buffer.
    let stereo = channel_mode == 2 && allocation.channel_end_mantissas().len() == 2;

    for (channel, &end_mantissa) in allocation.channel_end_mantissas().iter().enumerate() {
        if end_mantissa > 256 {
            return Err(ParseError::InvalidHeader("mantissa-range"));
        }

        let uses_aht = audio_frame
            .channel_uses_aht
            .get(channel)
            .copied()
            .unwrap_or(false);
        let channel_snr_offset =
            (((state.csnr_offset - 15) << 4) + state.channel_fsnr_offsets[channel]) << 2;
        if (!uses_aht || block == 0)
            && state.csnr_offset == 0
            && state.channel_fsnr_offsets[channel] == 0
        {
            state.channel_allocations[channel].clear_bap();
        } else if !uses_aht || block == 0 {
            state.channel_allocations[channel].allocate(
                0,
                end_mantissa,
                state.channel_fgain_codes[channel],
                channel_snr_offset,
                state.bit_allocation_params,
                state.sample_rate_index,
                &state.channel_delta_bit_allocation[channel],
                0,
                0,
                uses_aht,
            )?;
        }

        bittrace_ch(
            "mantissas_ch_start",
            block,
            channel as i32,
            reader.position(),
        );
        let coeffs = &mut channel_coeffs[if stereo { channel } else { 0 }];
        if uses_aht {
            if block == 0 {
                state.channel_allocations[channel].decode_aht_mantissas(
                    reader,
                    0,
                    end_mantissa,
                    &mut state.aht_channel_pre_mantissas[channel],
                )?;
            }
            state.channel_allocations[channel].extract_aht_coeffs(
                &state.aht_channel_pre_mantissas[channel],
                block,
                coeffs,
                0,
                end_mantissa,
            );
        } else {
            let channel_dither = dither.get(channel).copied().unwrap_or(false);
            state.channel_allocations[channel].decode_transform_coeffs(
                reader,
                coeffs,
                0,
                end_mantissa,
                &mut mantissa_state,
                channel_dither.then_some(&mut *dither_rng),
            )?;
        }
        if first_coupled_channel == Some(channel) {
            bittrace_ch("mantissas_cpl_start", block, -1, reader.position());
            let cpl_start = coupling_start_mantissa(state);
            let cpl_end = coupling_end_mantissa(state)?;
            if audio_frame.coupling_uses_aht {
                if block == 0 {
                    state.coupling_allocation.decode_aht_mantissas(
                        reader,
                        cpl_start,
                        cpl_end,
                        &mut state.aht_coupling_pre_mantissas,
                    )?;
                }
                state.coupling_allocation.extract_aht_coeffs(
                    &state.aht_coupling_pre_mantissas,
                    block,
                    coupling_coeffs,
                    cpl_start,
                    cpl_end,
                );
            } else {
                state.coupling_allocation.decode_transform_coeffs(
                    reader,
                    coupling_coeffs,
                    cpl_start,
                    cpl_end,
                    &mut mantissa_state,
                    None,
                )?;
            }
        }
        if state.chincpl[channel] {
            let channel_dither = dither.get(channel).copied().unwrap_or(false);
            apply_standard_coupling(
                state,
                channel,
                coeffs,
                coupling_coeffs,
                !audio_frame.coupling_uses_aht && channel_dither,
                dither_rng,
            );
        }
        if !stereo {
            // FFmpeg applies spectral extension after rematrixing; outside 2/0
            // there is no rematrixing, so SPX runs right away.
            if state.spx_in_use && state.chinspx[channel] {
                apply_spx_extension(
                    coeffs,
                    state,
                    channel,
                    spx_attenuation_code(audio_frame, channel),
                );
            }
            imdct[channel].apply(
                coeffs,
                block_switch.get(channel).copied().unwrap_or(false),
                &mut fullband_channels[channel][block_offset..block_offset + 256],
            );
        }
    }

    if stereo {
        apply_rematrixing(channel_coeffs, allocation, state);
        for (channel, coeffs) in channel_coeffs.iter_mut().enumerate() {
            // SPX copies from the sub-extension region, which rematrixing may
            // have just rewritten — keep FFmpeg's rematrix-then-SPX order.
            if state.spx_in_use && state.chinspx[channel] {
                apply_spx_extension(
                    coeffs,
                    state,
                    channel,
                    spx_attenuation_code(audio_frame, channel),
                );
            }
            imdct[channel].apply(
                coeffs,
                block_switch.get(channel).copied().unwrap_or(false),
                &mut fullband_channels[channel][block_offset..block_offset + 256],
            );
        }
    }

    if lfe_on {
        if let (Some(lfe_allocation), Some(lfe_imdct), Some(lfe_channel)) =
            (state.lfe_allocation.as_mut(), lfe_imdct, lfe_channel)
        {
            let uses_aht = audio_frame.lfe_uses_aht;
            let lfe_snr_offset = (((state.csnr_offset - 15) << 4) + state.lfe_fsnr_offset) << 2;
            if (!uses_aht || block == 0) && state.csnr_offset == 0 && state.lfe_fsnr_offset == 0 {
                lfe_allocation.clear_bap();
            } else if !uses_aht || block == 0 {
                lfe_allocation.allocate(
                    0,
                    LFE_END_MANTISSA,
                    state.lfe_fgain_code,
                    lfe_snr_offset,
                    state.bit_allocation_params,
                    state.sample_rate_index,
                    &DeltaBitAllocationState::default(),
                    0,
                    0,
                    uses_aht,
                )?;
            }

            bittrace_ch("mantissas_lfe_start", block, -2, reader.position());
            let coeffs = &mut channel_coeffs[0];
            if uses_aht {
                if block == 0 {
                    lfe_allocation.decode_aht_mantissas(
                        reader,
                        0,
                        LFE_END_MANTISSA,
                        &mut state.aht_lfe_pre_mantissas,
                    )?;
                }
                lfe_allocation.extract_aht_coeffs(
                    &state.aht_lfe_pre_mantissas,
                    block,
                    coeffs,
                    0,
                    LFE_END_MANTISSA,
                );
            } else {
                lfe_allocation.decode_transform_coeffs(
                    reader,
                    coeffs,
                    0,
                    LFE_END_MANTISSA,
                    &mut mantissa_state,
                    None,
                )?;
            }
            lfe_imdct.apply(
                coeffs,
                false,
                &mut lfe_channel[block_offset..block_offset + 256],
            );
        }
    }

    Ok(())
}

/// Apply stereo rematrixing to the two fullband channels' transform
/// coefficients in place (A/52 §7.5.4). On each flagged band the channels are
/// reconstructed from their transmitted sum/difference form: `L = c0 + c1`,
/// `R = c0 - c1`. Only bins below the smaller of the two channels' end mantissas
/// are touched (the coupled / SPX region above is shared, not rematrixed).
/// Mirrors FFmpeg `do_rematrixing`.
fn apply_rematrixing(
    coeffs: &mut [[f32; 256]; 2],
    allocation: &BlockAllocationInfo,
    state: &BlockSyntaxState,
) {
    let end_mantissas = allocation.channel_end_mantissas();
    let end = end_mantissas[0].min(end_mantissas[1]);
    for band in 0..state.num_rematrixing_bands {
        if !state.rematrixing_flags[band] {
            continue;
        }
        let band_end = end.min(REMATRIX_BAND_TAB[band + 1]);
        for bin in REMATRIX_BAND_TAB[band]..band_end {
            let left_in = coeffs[0][bin];
            coeffs[0][bin] += coeffs[1][bin];
            coeffs[1][bin] = left_in - coeffs[1][bin];
        }
    }
}

/// Apply spectral extension to fill the high-frequency bins of `coeffs`.
///
/// After mantissa decode, SPX channels only carry transform coefficients up to
/// the extension start. The extension region is synthesized by repeatedly
/// copying the low-frequency copy region `[spx_dst_start_freq,
/// spx_src_start_freq)`, wrapping at band boundaries that do not fit, measuring
/// each copied band's RMS energy prior to seam attenuation, applying an
/// optional notch attenuation at each wrap point, and scaling every band by its
/// signal-blend coordinate plus deterministic RMS-scaled uniform noise
/// (`nblend * spx_coord * rms_energy * u`, `u` in `[-1, 1]`). Mirrors ATSC A/52
/// Annex E and FFmpeg `ff_eac3_apply_spectral_extension`.
fn apply_spx_extension(
    coeffs: &mut [f32; 256],
    state: &mut BlockSyntaxState,
    channel: usize,
    attenuation_code: Option<u8>,
) {
    let Some(blends) = state.spx_signal_blend.get(channel) else {
        emit_aux_debug(format_args!(
            "spx_ext: no coordinates for channel {channel} (spx_in_use={} blend_len={})",
            state.spx_in_use,
            state.spx_signal_blend.len(),
        ));
        return;
    };
    let noise_blends = state
        .spx_noise_blend
        .get(channel)
        .map(Vec::as_slice)
        .unwrap_or(&[]);
    let src_start = state.spx_begin_subbnd * 12 + 25;
    let dst_start = state.spx_dst_start_freq;
    if dst_start >= src_start || state.nspxbnds == 0 || blends.len() < state.nspxbnds {
        return;
    }

    // Fill the extension by cycling through the copy region. The source
    // restarts at `dst_start` when a whole band no longer fits (a wrap,
    // notched below) or when it reaches the extension start; writes stay at
    // or above `src_start`, so the source bins are never clobbered — this is
    // position-identical to FFmpeg's copy-section memcpy loop.
    let mut wrap_flags = [false; SPX_MAX_SUBBANDS];
    wrap_flags[0] = true;
    let mut src = dst_start;
    let mut dst = src_start;
    for band in 0..state.nspxbnds {
        let band_size = state.spx_band_sizes.get(band).copied().unwrap_or_default();
        if src + band_size > src_start {
            src = dst_start;
            if let Some(flag) = wrap_flags.get_mut(band) {
                *flag = true;
            }
        }
        for _ in 0..band_size {
            if src == src_start {
                src = dst_start;
            }
            if dst >= 256 {
                break;
            }
            coeffs[dst] = coeffs[src];
            dst += 1;
            src += 1;
        }
    }

    // Measure each copied band's RMS energy before seam notch attenuation,
    // matching ATSC A/52 Annex E (and FFmpeg ff_eac3_apply_spectral_extension)
    // so seam attenuation does not depress the noise floor across the band.
    let mut rms_energy = [0.0f32; SPX_MAX_SUBBANDS];
    let mut bin = src_start;
    for band in 0..state.nspxbnds {
        let band_size = state.spx_band_sizes.get(band).copied().unwrap_or_default();
        let start = bin.min(256);
        let end = (bin + band_size).min(256);
        let noise_blend = noise_blends.get(band).copied().unwrap_or(0.0);
        if noise_blend != 0.0 && start < end {
            let band_slice = &coeffs[start..end];
            let sum_sq: f32 = band_slice.iter().map(|&c| c * c).sum();
            if let Some(slot) = rms_energy.get_mut(band) {
                *slot = (sum_sq / band_slice.len() as f32).sqrt();
            }
        }
        bin = end;
    }

    // Notch filter around the extension start and every wrap point.
    if let Some(code) = attenuation_code {
        let atten = spx_attenuation_factors(code);
        let mut bin = src_start - 2;
        for band in 0..state.nspxbnds {
            if wrap_flags.get(band).copied().unwrap_or(false) && bin + 5 <= 256 {
                coeffs[bin] *= atten[0];
                coeffs[bin + 1] *= atten[1];
                coeffs[bin + 2] *= atten[2];
                coeffs[bin + 3] *= atten[1];
                coeffs[bin + 4] *= atten[0];
            }
            bin += state.spx_band_sizes.get(band).copied().unwrap_or_default();
        }
    }

    // Scale each band by its signal-blend coordinate and inject RMS-scaled
    // uniform zero-mean noise when the noise blend factor is nonzero.
    let mut bin = src_start;
    for band in 0..state.nspxbnds {
        let band_size = state.spx_band_sizes.get(band).copied().unwrap_or_default();
        let scale = blends[band];
        let noise_blend = noise_blends.get(band).copied().unwrap_or(0.0);
        let start = bin.min(256);
        let end = (bin + band_size).min(256);
        let band_slice = &mut coeffs[start..end];
        let noise_scale = noise_blend * rms_energy.get(band).copied().unwrap_or(0.0);
        if noise_scale != 0.0 {
            for coeff in band_slice {
                let u = state.spx_noise_prng.next_uniform_bipolar();
                *coeff = *coeff * scale + noise_scale * u;
            }
        } else {
            for coeff in band_slice {
                *coeff *= scale;
            }
        }
        bin = end;
    }
}

/// SPX attenuation code for one channel, when transmitted in this frame's
/// header (FFmpeg `spx_atten_code`, -1 when absent).
fn spx_attenuation_code(audio_frame: &AudioFrameInfo, channel: usize) -> Option<u8> {
    audio_frame
        .spectral_extension_attenuation
        .get(channel)
        .copied()
        .flatten()
}

/// Notch attenuation factors for one 5-bit SPX attenuation code
/// (`ff_eac3_spx_atten_tab[code][bin] = 2^((bin+1)*(code+1)/-15)`).
fn spx_attenuation_factors(code: u8) -> [f32; 3] {
    SPX_ATTENUATION_FACTORS[usize::from(code & 0x1f)]
}

/// [`spx_attenuation_factors`] for every code: `2^(k * (code + 1) / -15)`
/// for k = 1, 2, 3, computed in f64 and rounded to f32 (the test below holds
/// the table to that).
const SPX_ATTENUATION_FACTORS: [[f32; 3]; 32] = [
    [0.9548416, 0.9117225, 0.8705506],
    [0.9117225, 0.8312379, 0.7578583],
    [0.8705506, 0.7578583, 0.659754],
    [0.8312379, 0.6909564, 0.57434916],
    [0.7937005, 0.62996054, 0.5],
    [0.7578583, 0.57434916, 0.4352753],
    [0.7236346, 0.52364707, 0.37892914],
    [0.6909564, 0.4774208, 0.329877],
    [0.659754, 0.4352753, 0.28717458],
    [0.62996054, 0.39685026, 0.25],
    [0.6015125, 0.3618173, 0.21763764],
    [0.57434916, 0.329877, 0.18946457],
    [0.5484125, 0.30075625, 0.1649385],
    [0.52364707, 0.27420625, 0.14358729],
    [0.5, 0.25, 0.125],
    [0.4774208, 0.22793062, 0.10881882],
    [0.45586124, 0.20780948, 0.094732285],
    [0.4352753, 0.18946457, 0.08246925],
    [0.41561896, 0.1727391, 0.071793646],
    [0.39685026, 0.15749013, 0.0625],
    [0.37892914, 0.14358729, 0.05440941],
    [0.3618173, 0.13091177, 0.047366142],
    [0.3454782, 0.1193552, 0.041234624],
    [0.329877, 0.10881882, 0.035896823],
    [0.31498027, 0.099212565, 0.03125],
    [0.30075625, 0.090454325, 0.027204705],
    [0.28717458, 0.08246925, 0.023683071],
    [0.27420625, 0.07518906, 0.020617312],
    [0.26182353, 0.06855156, 0.017948411],
    [0.25, 0.0625, 0.015625],
    [0.2387104, 0.056982655, 0.013602353],
    [0.22793062, 0.05195237, 0.011841536],
];

fn scan_frame_for_emdf(
    frame: &[u8],
    metadata_state: &mut MetadataParseState,
) -> (EmdfSource, Vec<EmdfBlockInfo>) {
    let blocks = scan_emdf_blocks_with_metadata_state(frame, metadata_state);
    let source = if blocks.is_empty() {
        EmdfSource::None
    } else {
        EmdfSource::FrameScanFallback
    };
    (source, blocks)
}

fn scan_emdf_blocks(data: &[u8]) -> Vec<EmdfBlockInfo> {
    let mut metadata_state = MetadataParseState::default();
    scan_emdf_blocks_with_metadata_state(data, &mut metadata_state)
}

fn scan_emdf_blocks_with_metadata_state(
    data: &[u8],
    metadata_state: &mut MetadataParseState,
) -> Vec<EmdfBlockInfo> {
    let mut blocks = Vec::new();
    let mut offset = 0usize;

    while offset + 4 <= data.len() {
        if data[offset] == 0x58 && data[offset + 1] == 0x38 {
            if let Some((block, next_offset)) =
                parse_emdf_block(data, offset, blocks.len(), metadata_state)
            {
                blocks.push(block);
                offset = next_offset;
                continue;
            }
        }
        offset += 1;
    }
    blocks
}

fn parse_emdf_block(
    frame: &[u8],
    sync_offset: usize,
    block_index: usize,
    metadata_state: &mut MetadataParseState,
) -> Option<(EmdfBlockInfo, usize)> {
    let mut reader = BitReader::with_offset(frame, sync_offset * 8);
    let sync = reader.read_bits(16)?;
    if sync != 0x5838 {
        return None;
    }
    let length = reader.read_bits(16)? as usize;
    let block_end_bit = reader.position() + length * 8;
    if block_end_bit > frame.len() * 8 {
        return None;
    }

    let version = match reader.read_bits(2)? {
        3 => 3 + reader.read_variable_bits(2)?,
        other => other,
    };
    if version != 0 {
        return None;
    }

    let key = match reader.read_bits(3)? {
        7 => 7 + reader.read_variable_bits(3)?,
        other => other,
    };
    if key != 0 {
        return None;
    }

    let mut payloads = Vec::new();
    while reader.position() < block_end_bit {
        let mut payload_id = reader.read_bits(5)?;
        if payload_id == 0 {
            break;
        }
        if payload_id == 0x1F {
            payload_id += reader.read_variable_bits(5)?;
        }

        let has_sample_offset = reader.read_bit()?;
        let sample_offset = if has_sample_offset {
            Some((reader.read_bits(12)? >> 1) as u16)
        } else {
            None
        };

        if reader.read_bit()? {
            reader.skip_variable_bits(11)?;
        }
        if reader.read_bit()? {
            reader.skip_variable_bits(2)?;
        }
        if reader.read_bit()? {
            reader.skip_bits(8)?;
        }

        let frame_not_aligned = reader.read_bit()?;
        if !frame_not_aligned {
            let mut frame_aligned = false;
            if !has_sample_offset {
                frame_aligned = reader.read_bit()?;
                if frame_aligned {
                    reader.skip_bits(2)?;
                }
            }
            if has_sample_offset || frame_aligned {
                reader.skip_bits(7)?;
            }
        }

        let payload_size_bytes = reader.read_variable_bits(8)? as usize;
        if reader.position() + payload_size_bytes * 8 > block_end_bit {
            return None;
        }

        let info = PayloadInfo {
            emdf_block_index: block_index,
            payload_id: payload_id as u8,
            payload_size_bytes,
            sample_offset,
        };
        let bytes = reader.read_bytes(payload_size_bytes)?;
        let (parsed, parse_error) =
            match parse_emdf_payload_body_with_state(info.payload_id, &bytes, metadata_state) {
                Ok(parsed) => (parsed, None),
                Err(err) => (ParsedEmdfPayloadData::Unknown, Some(err)),
            };

        payloads.push(EmdfPayloadInfo {
            info,
            bytes,
            parsed,
            parse_error,
        });
    }

    if payloads.is_empty() {
        return None;
    }

    Some((
        EmdfBlockInfo {
            sync_offset,
            payloads,
        },
        block_end_bit.div_ceil(8),
    ))
}

fn payload_name(payload_id: u8) -> &'static str {
    match payload_id {
        11 => "oamd",
        14 => "joc",
        _ => "unknown",
    }
}

fn log2_ceil(value: usize) -> usize {
    if value <= 1 {
        0
    } else {
        usize::BITS as usize - (value - 1).leading_zeros() as usize
    }
}

#[cfg(test)]
mod tests {
    use super::{
        AccessUnitInfo, AudioFrameInfo, BlockSyntaxState, CoreDecodeState, EmdfSource, ExpStrategy,
        FrameType, ParseError, apply_spx_extension, decode_block_core_pcm, inspect_access_unit,
        inspect_legacy_ac3_access_unit,
    };
    use crate::BedChannel;

    #[test]
    fn spx_attenuation_table_is_the_formula() {
        for code in 0..32u8 {
            let x = f64::from(code) + 1.0;
            let computed = [
                2f64.powf(x / -15.0) as f32,
                2f64.powf(2.0 * x / -15.0) as f32,
                2f64.powf(3.0 * x / -15.0) as f32,
            ];
            assert_eq!(
                super::spx_attenuation_factors(code).map(f32::to_bits),
                computed.map(f32::to_bits),
                "code {code}"
            );
        }
        // The code is five bits: higher bits are ignored.
        assert_eq!(
            super::spx_attenuation_factors(0x3f),
            super::spx_attenuation_factors(0x1f)
        );
    }

    #[test]
    fn legacy_ac3_inspect_sizes_44_1_khz_odd_frmsizecod_frames() {
        // 44.1 kHz, 384 kbps, frmsizecod=29: 836 words = 1672 bytes, not the
        // 1670 of the even neighbour. bsid=8, acmod=7 (3/2) with LFE.
        let mut frame = vec![0u8; 1672];
        frame[..7].copy_from_slice(&[0x0B, 0x77, 0x00, 0x00, 0x5D, 0x40, 0xE1]);

        let info = inspect_legacy_ac3_access_unit(&frame).expect("legacy AC-3 header");
        assert_eq!(info.frame_type, FrameType::LegacyAc3);
        assert_eq!(info.sample_rate, 44_100);
        assert_eq!(info.frame_size, 1672);
        assert_eq!(info.channels, 6);
        assert!(info.lfe_on);

        // The two-bytes-short slice the old sizing produced is now rejected up
        // front instead of being decoded with its tail missing.
        assert!(matches!(
            inspect_legacy_ac3_access_unit(&frame[..1670]),
            Err(ParseError::TruncatedFrame {
                expected: 1672,
                available: 1670,
            })
        ));
    }

    #[test]
    fn legacy_ac3_decode_preserves_dialnorm_heavy_and_all_six_block_drc_entries() {
        let frame_size = 1536usize; // 48 kHz, 384 kbps (fscod=0, frmsizecod=28)
        let block_words = [
            Some(0x80u8),
            Some(0xA0),
            None,
            Some(0xE0),
            Some(0x20),
            Some(0xC0),
        ];
        let mut bits = Vec::new();
        push_bits(&mut bits, 0x0B77, 16);
        push_bits(&mut bits, 0, 16);
        push_bits(&mut bits, 0, 2); // fscod = 48 kHz
        push_bits(&mut bits, 28, 6); // frmsizecod = 28 -> 1536 bytes
        push_bits(&mut bits, 8, 5); // bsid = 8 (legacy AC-3)
        push_bits(&mut bits, 0, 3); // bsmod
        push_bits(&mut bits, 7, 3); // acmod = 7 (3/2)
        push_bits(&mut bits, 0, 2); // cmixlev
        push_bits(&mut bits, 0, 2); // surmixlev
        push_bits(&mut bits, 1, 1); // lfeon = 1
        push_bits(&mut bits, 27, 5); // dialnorm = -27 dB
        push_bits(&mut bits, 1, 1); // compre = 1
        push_bits(&mut bits, 0xD0, 8); // compr = 0xD0
        push_bits(&mut bits, 0, 7); // langcode..addbsie

        for (block, dynrng) in block_words.iter().enumerate() {
            push_bits(&mut bits, 0, 5); // blksw
            push_bits(&mut bits, 0, 5); // dithflag
            if let Some(word) = dynrng {
                push_bits(&mut bits, 1, 1);
                push_bits(&mut bits, u32::from(*word), 8);
            } else {
                push_bits(&mut bits, 0, 1);
            }
            if block == 0 {
                push_bits(&mut bits, 1, 1); // cplstre
                push_bits(&mut bits, 0, 1); // cplinu
                for _ in 0..5 {
                    push_bits(&mut bits, 3, 2); // D45
                }
                push_bits(&mut bits, 1, 1); // lfeexpstr = D15
                for _ in 0..5 {
                    push_bits(&mut bits, 0, 6); // chbwcod = 0 -> endmant = 73 -> 6 D45 groups
                }
                for _ in 0..5 {
                    push_bits(&mut bits, 15, 4);
                    for _ in 0..6 {
                        push_bits(&mut bits, 62, 7);
                    }
                    push_bits(&mut bits, 0, 2);
                }
                push_bits(&mut bits, 15, 4);
                for _ in 0..2 {
                    push_bits(&mut bits, 62, 7);
                }
                push_bits(&mut bits, 1, 1); // baie
                push_bits(&mut bits, 0, 11);
                push_bits(&mut bits, 1, 1); // snroffste
                push_bits(&mut bits, 0, 6);
                for _ in 0..6 {
                    push_bits(&mut bits, 0, 7);
                }
            } else {
                push_bits(&mut bits, 0, 1); // cplstre
                for _ in 0..5 {
                    push_bits(&mut bits, 0, 2); // Reuse
                }
                push_bits(&mut bits, 0, 1); // lfeexpstr = Reuse
                push_bits(&mut bits, 0, 1); // baie = 0
                push_bits(&mut bits, 0, 1); // snroffste = 0
            }
            push_bits(&mut bits, 0, 1); // deltbaie = 0
            push_bits(&mut bits, 0, 1); // skiple = 0
        }

        let frame = bits_to_bytes(&bits, frame_size);
        let mut decoder = crate::PcmDecoder::new();
        let push = decoder
            .push_legacy_ac3_access_unit(&frame)
            .expect("legacy AC-3 frame decodes");

        assert_eq!(push.info.frame_type, FrameType::LegacyAc3);
        assert_eq!(push.info.dialogue_normalization[0], -27);
        assert!(push.info.heavy_compression_exists[0]);
        assert_eq!(push.info.heavy_compression_word[0], 0xD0);
        assert_eq!(push.info.block_drc.len(), 6);
        for (idx, expected) in block_words.iter().enumerate() {
            assert_eq!(
                push.info.block_drc[idx].dynamic_range_exists[0],
                expected.is_some(),
                "block {idx} exists mismatch"
            );
            if let Some(word) = expected {
                assert_eq!(
                    push.info.block_drc[idx].dynamic_range_word[0], *word,
                    "block {idx} word mismatch"
                );
            }
        }
    }

    fn push_bits(bits: &mut Vec<bool>, value: u32, width: usize) {
        for bit in (0..width).rev() {
            bits.push(((value >> bit) & 1) != 0);
        }
    }

    fn push_variable_bits(bits: &mut Vec<bool>, value: u32, width: usize) {
        push_bits(bits, value, width);
        bits.push(false);
    }

    fn bits_to_bytes(bits: &[bool], frame_size: usize) -> Vec<u8> {
        let mut bytes = vec![0u8; frame_size];
        for (index, bit) in bits.iter().copied().enumerate() {
            if bit {
                bytes[index >> 3] |= 1 << (7 - (index & 7));
            }
        }
        bytes
    }

    fn build_emdf_block(payload_id: u8, payload_bytes: &[u8]) -> Vec<u8> {
        let mut payload_bits = Vec::new();
        push_bits(&mut payload_bits, 0, 2);
        push_bits(&mut payload_bits, 0, 3);
        push_bits(&mut payload_bits, payload_id as u32, 5);
        push_bits(&mut payload_bits, 0, 1);
        push_bits(&mut payload_bits, 0, 1);
        push_bits(&mut payload_bits, 0, 1);
        push_bits(&mut payload_bits, 0, 1);
        push_bits(&mut payload_bits, 1, 1);
        push_variable_bits(&mut payload_bits, payload_bytes.len() as u32, 8);
        for &byte in payload_bytes {
            push_bits(&mut payload_bits, byte as u32, 8);
        }
        push_bits(&mut payload_bits, 0, 5);
        while payload_bits.len() % 8 != 0 {
            payload_bits.push(false);
        }

        let mut bits = Vec::new();
        push_bits(&mut bits, 0x5838, 16);
        push_bits(&mut bits, (payload_bits.len() / 8) as u32, 16);
        bits.extend(payload_bits);
        bits_to_bytes(&bits, bits.len().div_ceil(8))
    }

    pub(crate) fn build_minimal_eac3_frame(frame_size: usize) -> Vec<u8> {
        let mut bits = Vec::new();
        let frmsiz = ((frame_size / 2) - 1) as u32;

        push_bits(&mut bits, 0x0B77, 16);
        push_bits(&mut bits, 0, 2);
        push_bits(&mut bits, 0, 3);
        push_bits(&mut bits, frmsiz, 11);
        push_bits(&mut bits, 0, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 7, 3);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 16, 5);
        push_bits(&mut bits, 0, 5);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);

        let mut bytes = vec![0u8; frame_size];
        for (index, bit) in bits.iter().copied().enumerate() {
            if bit {
                bytes[index >> 3] |= 1 << (7 - (index & 7));
            }
        }
        bytes
    }

    fn push_zeroed_channel_exponents(
        bits: &mut Vec<bool>,
        strategy: ExpStrategy,
        end_mantissa: usize,
    ) {
        let groups = super::grouped_exponent_count(end_mantissa, strategy)
            .expect("channel exponent group count");
        push_bits(bits, 0, 4);
        for _ in 0..groups {
            push_bits(bits, 0, 7);
        }
        push_bits(bits, 0, 2);
    }

    fn push_zeroed_coupling_exponents(
        bits: &mut Vec<bool>,
        strategy: ExpStrategy,
        start_mantissa: usize,
        end_mantissa: usize,
    ) {
        let groups =
            super::grouped_exponent_count(end_mantissa.saturating_sub(start_mantissa), strategy)
                .expect("coupling exponent group count");
        push_bits(bits, 0, 4);
        for _ in 0..groups {
            push_bits(bits, 0, 7);
        }
    }

    fn build_single_block_payload(frame_type: FrameType, skip_bytes: &[u8]) -> Vec<u8> {
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 6);
        push_zeroed_channel_exponents(&mut bits, ExpStrategy::D45, 73);
        if frame_type == FrameType::Independent {
            push_bits(&mut bits, 0, 1);
        }
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, skip_bytes.len() as u32, 9);
        for &byte in skip_bytes {
            push_bits(&mut bits, byte as u32, 8);
        }
        bits_to_bytes(&bits, bits.len().div_ceil(8))
    }

    fn build_single_block_coupling_payload(frame_type: FrameType, skip_bytes: &[u8]) -> Vec<u8> {
        build_single_block_coupling_payload_with_dithflags(frame_type, skip_bytes, None)
    }

    fn build_single_block_coupling_payload_with_dithflags(
        frame_type: FrameType,
        skip_bytes: &[u8],
        dithflags: Option<&[bool; 3]>,
    ) -> Vec<u8> {
        let mut bits = Vec::new();
        if let Some(flags) = dithflags {
            for &flag in flags {
                push_bits(&mut bits, u32::from(flag), 1);
            }
        }
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 0, 4);
        push_bits(&mut bits, 0, 4);
        push_bits(&mut bits, 0, 1);
        for _ in 0..3 {
            push_bits(&mut bits, 0, 2);
            for _ in 0..3 {
                push_bits(&mut bits, 0, 4);
                push_bits(&mut bits, 0, 4);
            }
        }
        push_zeroed_coupling_exponents(&mut bits, ExpStrategy::D45, 37, 73);
        for _ in 0..3 {
            push_zeroed_channel_exponents(&mut bits, ExpStrategy::D45, 37);
        }
        if frame_type == FrameType::Independent {
            push_bits(&mut bits, 0, 1);
        }
        push_bits(&mut bits, 0, 3);
        push_bits(&mut bits, 0, 3);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, skip_bytes.len() as u32, 9);
        for &byte in skip_bytes {
            push_bits(&mut bits, byte as u32, 8);
        }
        bits_to_bytes(&bits, bits.len().div_ceil(8))
    }

    fn single_block_audio_frame(fullband_channels: usize, coupling_in_use: bool) -> AudioFrameInfo {
        AudioFrameInfo {
            exponent_strategies_embedded: true,
            adaptive_hybrid_transform_enabled: false,
            coupling_uses_aht: false,
            channel_uses_aht: Vec::new(),
            lfe_uses_aht: false,
            snr_offset_strategy: 0,
            transient_processing_enabled: false,
            block_switching_enabled: false,
            dithering_enabled: false,
            bit_allocation_mode_enabled: false,
            frame_gain_syntax_enabled: false,
            delta_bit_allocation_enabled: false,
            skip_field_syntax_enabled: true,
            spectral_extension_attenuation_enabled: false,
            coupling_strategy_updates: vec![coupling_in_use],
            coupling_in_use: vec![coupling_in_use],
            coupling_exponent_strategy: vec![coupling_in_use.then_some(ExpStrategy::D45)],
            channel_exponent_strategy: vec![vec![ExpStrategy::D45; fullband_channels]],
            lfe_exponent_strategy: Vec::new(),
            converter_exponent_strategy_present: false,
            converter_exponent_strategy: Vec::new(),
            frame_csnr_offset: Some(0),
            frame_fsnr_offset: Some(0),
            transient_processors: vec![None],
            spectral_extension_attenuation: vec![None],
            block_start_info_present: false,
            block_start_info_bit_len: 0,
            block_payload_start_bit_offset: 0,
        }
    }

    #[test]
    fn inspects_minimal_access_unit() {
        let frame = build_minimal_eac3_frame(32);
        let info = inspect_access_unit(&frame).expect("access unit should parse");
        assert_eq!(info.frame_size, 32);
        assert_eq!(info.bitstream_id, 16);
        assert_eq!(info.frame_type, FrameType::Independent);
        assert_eq!(info.sample_rate, 48_000);
        assert_eq!(info.num_blocks, 6);
        assert!(info.lfe_on);
        assert_eq!(info.channels, 6);
        assert_eq!(info.fullband_channels, 5);
        assert_eq!(info.audio_frame.channel_exponent_strategy.len(), 6);
        assert_eq!(
            info.audio_frame.channel_exponent_strategy[0][0],
            ExpStrategy::D15
        );
        assert!(info.audio_frame.converter_exponent_strategy_present);
        assert_eq!(info.emdf_source, EmdfSource::None);
    }

    #[test]
    fn rejects_short_input() {
        let err = inspect_access_unit(&[0x0B, 0x77, 0x00]).expect_err("short input");
        assert_eq!(err, ParseError::ShortPacket);
    }

    #[test]
    fn extracts_aux_data_from_single_block_skip_field() {
        let emdf = build_emdf_block(14, &[0xAA]);
        assert_eq!(super::scan_emdf_blocks(&emdf).len(), 1);
        let block_payload = build_single_block_payload(FrameType::Independent, &emdf);
        let audio_frame = super::AudioFrameInfo {
            exponent_strategies_embedded: true,
            adaptive_hybrid_transform_enabled: false,
            coupling_uses_aht: false,
            channel_uses_aht: Vec::new(),
            lfe_uses_aht: false,
            snr_offset_strategy: 0,
            transient_processing_enabled: false,
            block_switching_enabled: false,
            dithering_enabled: false,
            bit_allocation_mode_enabled: false,
            frame_gain_syntax_enabled: false,
            delta_bit_allocation_enabled: false,
            skip_field_syntax_enabled: true,
            spectral_extension_attenuation_enabled: false,
            coupling_strategy_updates: vec![false],
            coupling_in_use: vec![false],
            coupling_exponent_strategy: vec![None],
            channel_exponent_strategy: vec![vec![ExpStrategy::D45]],
            lfe_exponent_strategy: Vec::new(),
            converter_exponent_strategy_present: false,
            converter_exponent_strategy: Vec::new(),
            frame_csnr_offset: Some(0),
            frame_fsnr_offset: Some(0),
            transient_processors: vec![None],
            spectral_extension_attenuation: vec![None],
            block_start_info_present: false,
            block_start_info_bit_len: 0,
            block_payload_start_bit_offset: 0,
        };

        let skip_fields = super::collect_skip_fields(
            &block_payload,
            FrameType::Independent,
            1,
            1,
            1,
            false,
            &audio_frame,
            None,
            block_payload.len() * 8,
            0,
            &mut Vec::new(),
        )
        .expect("single-block payload should parse");

        assert_eq!(skip_fields.len(), 1);
        assert_eq!(skip_fields[0].block_index, Some(0));
        assert_eq!(skip_fields[0].bytes, emdf);
        assert_eq!(super::scan_emdf_blocks(&skip_fields[0].bytes).len(), 1);
    }

    #[test]
    fn accepts_zero_padded_tail_without_block_start_info() {
        let emdf = build_emdf_block(14, &[0xAA]);
        let mut block_payload = build_single_block_payload(FrameType::Independent, &emdf);
        block_payload.extend_from_slice(&[0u8; 16]);

        let audio_frame = single_block_audio_frame(1, false);
        let mut state = BlockSyntaxState::new(1, false, 0);

        let skip_fields = super::collect_skip_fields_without_block_start(
            &block_payload,
            FrameType::Independent,
            1,
            1,
            1,
            false,
            &audio_frame,
            block_payload.len() * 8,
            &mut state,
            &mut Vec::new(),
        )
        .expect("single-block payload with zero padding should parse");

        assert_eq!(skip_fields.len(), 1);
        assert_eq!(skip_fields[0].bytes, emdf);
    }

    #[test]
    fn accepts_zero_padded_tail_with_footer_prefix_without_block_start_info() {
        let emdf = build_emdf_block(14, &[0xAA]);
        let mut block_payload = build_single_block_payload(FrameType::Independent, &emdf);
        block_payload.extend_from_slice(&[0u8; 16]);
        block_payload.push(0x02);

        let audio_frame = single_block_audio_frame(1, false);
        let mut state = BlockSyntaxState::new(1, false, 0);

        let skip_fields = super::collect_skip_fields_without_block_start(
            &block_payload,
            FrameType::Independent,
            1,
            1,
            1,
            false,
            &audio_frame,
            block_payload.len() * 8,
            &mut state,
            &mut Vec::new(),
        )
        .expect("single-block payload with footer prefix should parse");

        assert_eq!(skip_fields.len(), 1);
        assert_eq!(skip_fields[0].bytes, emdf);
    }

    #[test]
    fn extracts_aux_data_from_single_block_coupling_without_block_start_info() {
        let emdf = build_emdf_block(14, &[0xAA]);
        let block_payload = build_single_block_coupling_payload(FrameType::Independent, &emdf);
        let audio_frame = single_block_audio_frame(3, true);
        let mut state = BlockSyntaxState::new(3, false, 0);

        let skip_fields = super::collect_skip_fields_without_block_start(
            &block_payload,
            FrameType::Independent,
            1,
            3,
            3,
            false,
            &audio_frame,
            block_payload.len() * 8,
            &mut state,
            &mut Vec::new(),
        )
        .expect("single-block payload with coupling should parse");

        assert_eq!(skip_fields.len(), 1);
        assert_eq!(skip_fields[0].bytes, emdf);
    }

    #[test]
    fn decodes_single_block_coupling_pcm_to_silence() {
        let payload = build_single_block_coupling_payload_with_dithflags(
            FrameType::Independent,
            &[],
            Some(&[false, false, false]),
        );
        let mut audio_frame = single_block_audio_frame(3, true);
        audio_frame.dithering_enabled = true;
        let info = AccessUnitInfo {
            frame_size: payload.len(),
            bitstream_id: 16,
            frame_type: FrameType::Independent,
            substreamid: 0,
            sample_rate: 48_000,
            num_blocks: 1,
            channel_mode: 3,
            channels: 3,
            fullband_channels: 3,
            lfe_on: false,
            dependent_channel_map: None,
            dialogue_normalization: [-31, -31],
            heavy_compression_exists: [false, false],
            heavy_compression_word: [0, 0],
            addbsi_present: false,
            extension_type_a: false,
            complexity_index_type_a: 0,
            mixing_metadata_present: false,
            informational_metadata_present: false,
            addbsi_bytes: Vec::new(),
            body_start_bit_offset: 0,
            audio_frame: audio_frame.clone(),
            block_drc: Vec::new(),
            skip_fields: Vec::new(),
            trailing_aux_data: Vec::new(),
            aux_data: Vec::new(),
            aux_parse_status: super::AuxParseStatus::Disabled,
            emdf_source: EmdfSource::None,
            emdf_blocks: Vec::new(),
            emdf_block_count: 0,
            first_emdf_sync_offset: None,
        };
        let mut state = BlockSyntaxState::new(3, false, 0);
        let mut reader = super::BitReader::new(&payload);
        let mut imdct = vec![
            super::ImdctState::new(),
            super::ImdctState::new(),
            super::ImdctState::new(),
        ];
        let mut dither_rng = super::DitherRng::new();
        let mut channels = vec![vec![1.0f32; 256], vec![1.0f32; 256], vec![1.0f32; 256]];

        decode_block_core_pcm(
            &mut reader,
            0,
            &info,
            &mut audio_frame,
            &mut state,
            &mut imdct,
            None,
            &mut dither_rng,
            &mut channels,
            None,
            None,
        )
        .expect("coupling PCM block should decode");

        assert!(
            channels
                .iter()
                .flat_map(|channel| channel.iter())
                .all(|sample| sample.abs() < 1e-6)
        );
    }

    #[test]
    fn pcm_channel_order_supports_dual_mono_and_rear_center_layouts() {
        assert_eq!(
            super::fullband_channel_order(0).expect("dual mono should map"),
            &[BedChannel::Center, BedChannel::Center]
        );
        assert_eq!(
            super::fullband_channel_order(4).expect("rear-center stereo should map"),
            &[
                BedChannel::FrontLeft,
                BedChannel::FrontRight,
                BedChannel::RearCenter,
            ]
        );
        assert_eq!(
            super::fullband_channel_order(5).expect("rear-center 4.0 should map"),
            &[
                BedChannel::FrontLeft,
                BedChannel::Center,
                BedChannel::FrontRight,
                BedChannel::RearCenter,
            ]
        );
    }

    #[test]
    fn ac3_convert_frame_type_uses_general_pcm_path() {
        let mut frame = build_single_block_payload(FrameType::Ac3Convert, &[]);
        frame.resize(32, 0);
        let info = AccessUnitInfo {
            frame_size: frame.len(),
            bitstream_id: 16,
            frame_type: FrameType::Ac3Convert,
            substreamid: 0,
            sample_rate: 48_000,
            num_blocks: 1,
            channel_mode: 1,
            channels: 1,
            fullband_channels: 1,
            lfe_on: false,
            dependent_channel_map: None,
            dialogue_normalization: [-31, -31],
            heavy_compression_exists: [false, false],
            heavy_compression_word: [0, 0],
            addbsi_present: false,
            extension_type_a: false,
            complexity_index_type_a: 0,
            mixing_metadata_present: false,
            informational_metadata_present: false,
            addbsi_bytes: Vec::new(),
            body_start_bit_offset: 0,
            audio_frame: single_block_audio_frame(1, false),
            block_drc: Vec::new(),
            skip_fields: Vec::new(),
            trailing_aux_data: Vec::new(),
            aux_data: Vec::new(),
            aux_parse_status: super::AuxParseStatus::Disabled,
            emdf_source: EmdfSource::None,
            emdf_blocks: Vec::new(),
            emdf_block_count: 0,
            first_emdf_sync_offset: None,
        };

        let mut state = CoreDecodeState::default();
        let pcm = super::decode_core_pcm_frame_with_state(&frame, &info, &mut state)
            .expect("converted frame should decode through PCM path");
        assert_eq!(pcm.sample_rate, 48_000);
        assert_eq!(pcm.fullband_channel_order, vec![BedChannel::Center]);
    }

    #[test]
    fn spx_extension_copies_low_band_and_applies_signal_blend() {
        // Extension bins are filled by walking the copy region
        // [spx_dst_start_freq, spx_src_start_freq) once per band, then scaled
        // by that band's signal-blend coordinate (FFmpeg
        // ff_eac3_apply_spectral_extension).
        const BLENDS: [f32; 6] = [0.5, 2.0, 1.0, 0.25, 4.0, 0.125];
        let mut state = BlockSyntaxState::new(1, false, 0);
        state.spx_in_use = true;
        state.spx_begin_subbnd = 8;
        state.spx_end_subbnd = 14;
        state.spx_dst_start_freq = 25;
        state.spx_dst_end_freq = 14 * 12 + 25;
        state.spx_band_sizes = vec![12; 6];
        state.nspxbnds = 6;
        state.spx_signal_blend = vec![BLENDS.to_vec()];
        state.spx_noise_blend = vec![vec![0.0; 6]];
        state.chinspx = vec![true];

        // src_start = 8 * 12 + 25; the copy region [25, 121) holds 96 bins,
        // enough for all 6 bands of 12 without wrapping.
        let src_start = 8 * 12 + 25;
        let mut coeffs = [0.0f32; 256];
        for bin in 0..src_start {
            coeffs[bin] = bin as f32;
        }

        apply_spx_extension(&mut coeffs, &mut state, 0, None);

        for (band, scale) in BLENDS.iter().enumerate() {
            for offset in 0..12 {
                let dst = src_start + band * 12 + offset;
                let src = state.spx_dst_start_freq + band * 12 + offset;
                let expected = src as f32 * scale;
                assert!(
                    (coeffs[dst] - expected).abs() < 1e-3,
                    "band {band} bin {dst}: expected {expected}, got {}",
                    coeffs[dst]
                );
            }
        }

        // The source region below the extension is left untouched.
        for bin in 0..src_start {
            assert!((coeffs[bin] - bin as f32).abs() < 1e-6);
        }
        // Nothing is written past the extension end (14 * 12 + 25).
        for bin in (14 * 12 + 25)..256 {
            assert!(coeffs[bin].abs() < 1e-6, "bin {bin} should stay zero");
        }
    }

    fn push_spx_block_bits(bits: &mut Vec<bool>, spxblnd: u8) {
        // Mono (acmod=1) block 0 SPX strategy + coordinates:
        // dst_start_code=0 (25), spxbegf=4 (subbnd 6, bin 97),
        // spxendf=6 (subbnd 15, bin 205), 9 bands of 12 bins,
        // mstrspxco=0, spxcoexp=4, spxcomant=0 => spx_coord = 1.0.
        push_bits(bits, 1, 1); // spxinu
        push_bits(bits, 0, 2); // spxcopystrt = 0 -> dst_start = 25
        push_bits(bits, 4, 3); // spxbegf = 4 -> begin_subbnd = 6 (bin 97)
        push_bits(bits, 6, 3); // spxendf = 6 -> end_subbnd = 15 (bin 205)
        push_bits(bits, 1, 1); // spxbndstrce = 1
        for _ in 7..15 {
            push_bits(bits, 0, 1); // 9 distinct 12-bin bands
        }
        push_bits(bits, u32::from(spxblnd), 5); // spxblnd
        push_bits(bits, 0, 2); // mstrspxco = 0
        for _ in 0..9 {
            push_bits(bits, 4, 4); // spxcoexp = 4
            push_bits(bits, 0, 2); // spxcomant = 0 -> (0 + 4) << 21 / 2^23 = 1.0
        }
    }

    fn build_single_block_spx_eac3_frame(spxblnd: u8) -> Vec<u8> {
        const FRAME_SIZE: usize = 512;
        let mut bits = Vec::new();
        let frmsiz = ((FRAME_SIZE / 2) - 1) as u32;

        // Syncframe header: 48 kHz, 1 block, mono (acmod=1), no LFE, bsid=16.
        push_bits(&mut bits, 0x0B77, 16); // syncword
        push_bits(&mut bits, 0, 2); // strmtyp = Independent
        push_bits(&mut bits, 0, 3); // substreamid = 0
        push_bits(&mut bits, frmsiz, 11); // frmsiz
        push_bits(&mut bits, 0, 2); // fscod = 48 kHz
        push_bits(&mut bits, 0, 2); // numblkscod = 0 (1 block)
        push_bits(&mut bits, 1, 3); // acmod = 1 (1/0 Mono)
        push_bits(&mut bits, 0, 1); // lfeon = 0
        push_bits(&mut bits, 16, 5); // bsid = 16 (E-AC-3)
        push_bits(&mut bits, 0, 5); // dialnorm
        push_bits(&mut bits, 0, 1); // compre
        push_bits(&mut bits, 0, 1); // mixmdate
        push_bits(&mut bits, 0, 1); // infomdate
        push_bits(&mut bits, 0, 1); // convsync (Independent && num_blocks != 6)
        push_bits(&mut bits, 0, 1); // addbsie

        // Audio frame header (num_blocks = 1).
        push_bits(&mut bits, 0, 2); // snroffststr = 0 (frame SNR)
        push_bits(&mut bits, 0, 1); // transproce
        push_bits(&mut bits, 0, 1); // blkswe
        push_bits(&mut bits, 0, 1); // dithflag
        push_bits(&mut bits, 0, 1); // bamode
        push_bits(&mut bits, 0, 1); // frmfgaincode
        push_bits(&mut bits, 0, 1); // dbaflde
        push_bits(&mut bits, 0, 1); // skipflde
        push_bits(&mut bits, 0, 1); // spxattene
        push_bits(&mut bits, 1, 2); // chexpstr[0][0] = D15
        push_bits(&mut bits, 0, 1); // convexpstre = 0
        push_bits(&mut bits, 45, 6); // frame csnr offset (high bit allocation)
        push_bits(&mut bits, 15, 4); // frame fsnr offset

        // Audio block 0.
        push_bits(&mut bits, 0, 1); // dynrnge = 0
        push_spx_block_bits(&mut bits, spxblnd);

        // Channel 0 exponents (D15, end_mantissa = 97 -> 32 groups, all exp = 6).
        let groups =
            super::grouped_exponent_count(97, ExpStrategy::D15).expect("D15 exponent group count");
        push_bits(&mut bits, 6, 4); // absexp = 6
        for _ in 0..groups {
            push_bits(&mut bits, 62, 7); // differential code (0, 0, 0)
        }
        push_bits(&mut bits, 0, 2); // gainrng = 0

        push_bits(&mut bits, 0, 1); // convsnroffste = 0

        let mut bytes = bits_to_bytes(&bits, FRAME_SIZE);
        let payload_start = bits.len().div_ceil(8);
        // Deterministic non-zero mantissa payload so the copy region [25, 97)
        // carries broadband energy for SPX synthesis.
        for (i, byte) in bytes[payload_start..FRAME_SIZE - 2].iter_mut().enumerate() {
            *byte = ((i.wrapping_mul(73).wrapping_add(0x5A)) & 0xFF) as u8;
        }
        bytes
    }

    #[test]
    fn read_spx_computes_signal_and_noise_blend_factors() {
        for spxblnd in [0u8, 8, 16, 31] {
            let mut bits = Vec::new();
            push_spx_block_bits(&mut bits, spxblnd);
            let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));

            let mut reader = super::BitReader::new(&bytes);
            let mut state = BlockSyntaxState::new(1, false, 0);
            super::read_spx(&mut reader, 0, 1, 1, &mut state).expect("read_spx should parse");

            assert!(state.spx_in_use);
            assert_eq!(state.nspxbnds, 9);
            assert_eq!(state.spx_signal_blend[0].len(), 9);
            assert_eq!(state.spx_noise_blend[0].len(), 9);

            let spx_blend = f32::from(spxblnd) / 32.0;
            let mut bin = state.spx_begin_subbnd * 12 + 25;
            for band in 0..state.nspxbnds {
                let band_size = state.spx_band_sizes[band];
                let nratio = ((bin + (band_size >> 1)) as f32 / state.spx_dst_end_freq as f32
                    - spx_blend)
                    .clamp(0.0, 1.0);
                let expected_s = (1.0 - nratio).sqrt();
                let expected_n = (3.0 * nratio).sqrt();
                let s = state.spx_signal_blend[0][band];
                let n = state.spx_noise_blend[0][band];
                assert!(
                    (s - expected_s).abs() < 1e-6,
                    "spxblnd={spxblnd} band={band}: expected sblend {expected_s}, got {s}"
                );
                assert!(
                    (n - expected_n).abs() < 1e-6,
                    "spxblnd={spxblnd} band={band}: expected nblend {expected_n}, got {n}"
                );
                // Energy conservation identity: sblend^2 + nblend^2 / 3 == 1.0.
                let total_power = s * s + (n * n) / 3.0;
                assert!(
                    (total_power - 1.0).abs() < 1e-5,
                    "spxblnd={spxblnd} band={band}: power sum {total_power} != 1.0"
                );
                bin += band_size;
            }

            // clear_spx clears spx_noise_blend without resetting the PRNG seed.
            let _ = state.spx_noise_prng.next_uniform_bipolar();
            let prng_before = state.spx_noise_prng.0;
            state.clear_spx();
            assert!(state.spx_noise_blend.is_empty());
            assert!(state.spx_signal_blend.is_empty());
            assert_eq!(state.spx_noise_prng.0, prng_before);
        }
    }

    #[test]
    fn spx_extension_preserves_band_rms_energy_and_is_deterministic() {
        const BLOCKS: usize = 512;

        for spxblnd in [0u8, 8, 16, 31] {
            let mut bits = Vec::new();
            push_spx_block_bits(&mut bits, spxblnd);
            let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));

            let mut reader_a = super::BitReader::new(&bytes);
            let mut state_a = BlockSyntaxState::new(1, false, 0);
            super::read_spx(&mut reader_a, 0, 1, 1, &mut state_a).expect("read_spx should parse");

            let mut reader_b = super::BitReader::new(&bytes);
            let mut state_b = BlockSyntaxState::new(1, false, 0);
            super::read_spx(&mut reader_b, 0, 1, 1, &mut state_b).expect("read_spx should parse");

            let src_start = state_a.spx_begin_subbnd * 12 + 25;
            let mut base_coeffs = [0.0f32; 256];
            for bin in 0..src_start {
                let phase = bin as f32 * 0.37;
                base_coeffs[bin] = 0.25 * phase.sin() + 0.15 * (phase * 2.1).cos();
            }

            // Measure pre-scale copied band RMS directly from a zero-noise copy.
            let mut ref_state = state_a.clone();
            ref_state.spx_signal_blend[0].fill(1.0);
            ref_state.spx_noise_blend[0].fill(0.0);
            let mut ref_coeffs = base_coeffs;
            apply_spx_extension(&mut ref_coeffs, &mut ref_state, 0, None);

            let mut expected_band_power = vec![0.0f64; state_a.nspxbnds];
            let mut bin = src_start;
            for (band, &band_size) in state_a.spx_band_sizes.iter().enumerate() {
                let sum_sq: f64 = ref_coeffs[bin..bin + band_size]
                    .iter()
                    .map(|&c| f64::from(c) * f64::from(c))
                    .sum();
                expected_band_power[band] = sum_sq / band_size as f64;
                bin += band_size;
            }

            let mut measured_band_power = vec![0.0f64; state_a.nspxbnds];
            for _ in 0..BLOCKS {
                let mut coeffs_a = base_coeffs;
                let mut coeffs_b = base_coeffs;
                apply_spx_extension(&mut coeffs_a, &mut state_a, 0, None);
                apply_spx_extension(&mut coeffs_b, &mut state_b, 0, None);

                // Deterministic repeatability across fresh decoder states.
                assert_eq!(
                    coeffs_a, coeffs_b,
                    "spxblnd={spxblnd} must be deterministic"
                );

                let mut b_bin = src_start;
                for (band, &band_size) in state_a.spx_band_sizes.iter().enumerate() {
                    let sum_sq: f64 = coeffs_a[b_bin..b_bin + band_size]
                        .iter()
                        .map(|&c| f64::from(c) * f64::from(c))
                        .sum();
                    measured_band_power[band] += sum_sq / band_size as f64;
                    b_bin += band_size;
                }
            }

            for band in 0..state_a.nspxbnds {
                let avg_power = measured_band_power[band] / BLOCKS as f64;
                let db_err = 10.0 * (avg_power / expected_band_power[band]).log10();
                assert!(
                    db_err.abs() < 0.35,
                    "spxblnd={spxblnd} band={band}: RMS energy error {db_err:.3} dB exceeds +/-0.35 dB"
                );
            }
        }

        // Guard edge cases: empty band (band_len == 0) and missing/short spx_noise_blend.
        let mut edge_state = BlockSyntaxState::new(1, false, 0);
        edge_state.spx_in_use = true;
        edge_state.spx_begin_subbnd = 8;
        edge_state.spx_end_subbnd = 10;
        edge_state.spx_dst_start_freq = 25;
        edge_state.spx_dst_end_freq = 10 * 12 + 25;
        edge_state.spx_band_sizes = vec![0, 12];
        edge_state.nspxbnds = 2;
        edge_state.spx_signal_blend = vec![vec![0.5, 0.75]];
        edge_state.spx_noise_blend = vec![vec![1.0]]; // shorter than nspxbnds
        edge_state.chinspx = vec![true];

        let mut coeffs = [0.0f32; 256];
        for (i, coeff) in coeffs.iter_mut().enumerate().take(8 * 12 + 25) {
            *coeff = i as f32 * 0.01;
        }
        apply_spx_extension(&mut coeffs, &mut edge_state, 0, None);
        assert!(coeffs.iter().all(|c| c.is_finite()));
        for offset in 0..12 {
            let expected = (25 + offset) as f32 * 0.01 * 0.75;
            assert!((coeffs[8 * 12 + 25 + offset] - expected).abs() < 1e-6);
        }
    }

    #[test]
    fn spx_extension_measures_band_rms_before_seam_attenuation() {
        // Isolated 12-bin band with only the first copied coefficient nonzero:
        // seam notch attenuation (code 31) attenuates the wrap bin by atten[2]
        // (~0.011842, -38.53 dB), but ATSC A/52 Annex E measures copied-band
        // RMS before seam attenuation so the noise contribution across the band
        // is unaffected by seam notching.
        let nratio = 0.75f32;
        let sblend = (1.0 - nratio).sqrt();
        let nblend = (3.0 * nratio).sqrt();
        let mut state_no_atten = BlockSyntaxState::new(1, false, 0);
        state_no_atten.spx_in_use = true;
        state_no_atten.spx_begin_subbnd = 2; // src_start = 49
        state_no_atten.spx_end_subbnd = 3; // dst_end = 61
        state_no_atten.spx_dst_start_freq = 25;
        state_no_atten.spx_dst_end_freq = 61;
        state_no_atten.spx_band_sizes = vec![12];
        state_no_atten.nspxbnds = 1;
        state_no_atten.spx_signal_blend = vec![vec![sblend]];
        state_no_atten.spx_noise_blend = vec![vec![nblend]];
        state_no_atten.chinspx = vec![true];
        let mut state_atten = state_no_atten.clone();

        let src_start = 49usize;
        let mut coeffs_no_atten = [0.0f32; 256];
        coeffs_no_atten[25] = 1.0; // only the first copied bin is nonzero
        let mut coeffs_atten = coeffs_no_atten;

        apply_spx_extension(&mut coeffs_no_atten, &mut state_no_atten, 0, None);
        apply_spx_extension(&mut coeffs_atten, &mut state_atten, 0, Some(31));

        let atten = super::spx_attenuation_factors(31);
        let expected_rms = (1.0f32 / 12.0f32).sqrt();
        let expected_noise_scale = nblend * expected_rms;
        let mut expected_prng = super::SpxNoisePrng::new();
        for offset in 0..12 {
            let bin = src_start + offset;
            let u = expected_prng.next_uniform_bipolar();
            let expected_signal_atten = if offset == 0 {
                1.0 * atten[2] * sblend
            } else {
                0.0
            };
            let expected_val = expected_signal_atten + expected_noise_scale * u;
            assert!(
                (coeffs_atten[bin] - expected_val).abs() < 1e-6,
                "isolated seam bin offset={offset}: expected {expected_val}, got {}",
                coeffs_atten[bin]
            );
            if offset > 0 {
                assert_eq!(
                    coeffs_atten[bin].to_bits(),
                    coeffs_no_atten[bin].to_bits(),
                    "noise-only bin offset={offset} must not be depressed by seam attenuation"
                );
            }
        }

        // Multi-band broadband independent expected-value regression covering
        // nonzero attenuation codes (including an interior wrap seam at band 6).
        const BLOCKS: usize = 512;
        let mut bits = Vec::new();
        push_spx_block_bits(&mut bits, 0); // spxblnd = 0 -> strong noise blending
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        let mut template_state = BlockSyntaxState::new(1, false, 0);
        super::read_spx(&mut reader, 0, 1, 1, &mut template_state).expect("read_spx should parse");

        let src_start = template_state.spx_begin_subbnd * 12 + 25; // 97
        let dst_start = template_state.spx_dst_start_freq; // 25
        let mut base_coeffs = [0.0f32; 256];
        for bin in 0..src_start {
            let phase = bin as f32 * 0.37;
            base_coeffs[bin] = 0.25 * phase.sin() + 0.15 * (phase * 2.1).cos();
        }

        for code in [15u8, 31u8] {
            let atten = super::spx_attenuation_factors(code);

            // Independently compute copied bins, pre-attenuation band RMS, and
            // post-attenuation scaled signal component without calling
            // apply_spx_extension.
            let mut copied = base_coeffs;
            let mut wrap_flags = vec![false; template_state.nspxbnds];
            wrap_flags[0] = true;
            let mut src = dst_start;
            let mut dst = src_start;
            for (band, &band_size) in template_state.spx_band_sizes.iter().enumerate() {
                if src + band_size > src_start {
                    src = dst_start;
                    wrap_flags[band] = true;
                }
                for _ in 0..band_size {
                    if src == src_start {
                        src = dst_start;
                    }
                    copied[dst] = copied[src];
                    dst += 1;
                    src += 1;
                }
            }
            assert!(
                wrap_flags[0] && wrap_flags[6],
                "expected wrap seams at bands 0 and 6"
            );

            let mut expected_rms = vec![0.0f64; template_state.nspxbnds];
            let mut bin = src_start;
            for (band, &band_size) in template_state.spx_band_sizes.iter().enumerate() {
                let sum_sq: f64 = copied[bin..bin + band_size]
                    .iter()
                    .map(|&c| f64::from(c) * f64::from(c))
                    .sum();
                expected_rms[band] = (sum_sq / band_size as f64).sqrt();
                bin += band_size;
            }

            let mut notched = copied;
            let mut nbin = src_start - 2;
            for (band, &band_size) in template_state.spx_band_sizes.iter().enumerate() {
                if wrap_flags[band] {
                    notched[nbin] *= atten[0];
                    notched[nbin + 1] *= atten[1];
                    notched[nbin + 2] *= atten[2];
                    notched[nbin + 3] *= atten[1];
                    notched[nbin + 4] *= atten[0];
                }
                nbin += band_size;
            }

            // Analytical expected power per band:
            // E[coeff^2] = mean((notched * sblend)^2) + (nblend * pre_atten_rms)^2 / 3.
            let mut expected_band_power = vec![0.0f64; template_state.nspxbnds];
            let mut bin = src_start;
            for (band, &band_size) in template_state.spx_band_sizes.iter().enumerate() {
                let s = f64::from(template_state.spx_signal_blend[0][band]);
                let n = f64::from(template_state.spx_noise_blend[0][band]);
                let sig_power: f64 = notched[bin..bin + band_size]
                    .iter()
                    .map(|&c| {
                        let v = f64::from(c) * s;
                        v * v
                    })
                    .sum::<f64>()
                    / band_size as f64;
                let noise_power = (n * expected_rms[band]).powi(2) / 3.0;
                expected_band_power[band] = sig_power + noise_power;
                bin += band_size;
            }

            let mut state = template_state.clone();
            let mut measured_band_power = vec![0.0f64; template_state.nspxbnds];
            for _ in 0..BLOCKS {
                let mut coeffs = base_coeffs;
                apply_spx_extension(&mut coeffs, &mut state, 0, Some(code));
                let mut b_bin = src_start;
                for (band, &band_size) in template_state.spx_band_sizes.iter().enumerate() {
                    let sum_sq: f64 = coeffs[b_bin..b_bin + band_size]
                        .iter()
                        .map(|&c| f64::from(c) * f64::from(c))
                        .sum();
                    measured_band_power[band] += sum_sq / band_size as f64;
                    b_bin += band_size;
                }
            }

            for band in 0..template_state.nspxbnds {
                let avg_power = measured_band_power[band] / BLOCKS as f64;
                let db_err = 10.0 * (avg_power / expected_band_power[band]).log10();
                assert!(
                    db_err.abs() < 0.35,
                    "atten_code={code} band={band}: RMS energy error {db_err:.3} dB vs independent expected value exceeds +/-0.35 dB"
                );
            }
        }
    }

    #[test]
    fn pcm_decoder_spx_preserves_high_band_energy_and_repeats_deterministically() {
        use rustfft::{FftPlanner, num_complex::Complex};

        const WARMUP_FRAMES: usize = 4;
        const MEASURE_FRAMES: usize = 128;
        const FFT_LEN: usize = 512;

        let mut planner = FftPlanner::<f32>::new();
        let fft = planner.plan_fft_forward(FFT_LEN);

        // Compute steady-state high-frequency energy in the SPX extension range
        // [97, 205) (corresponding to 512-point FFT bins [97, 205) at 48 kHz)
        // by averaging Hann-windowed 512-sample FFT frames across decoded PCM.
        let measure_high_band_energy = |spxblnd: u8| -> (f64, Vec<f32>) {
            let frame = build_single_block_spx_eac3_frame(spxblnd);
            let mut decoder = crate::PcmDecoder::new();
            let mut all_samples = Vec::with_capacity((WARMUP_FRAMES + MEASURE_FRAMES) * 256);

            for _ in 0..(WARMUP_FRAMES + MEASURE_FRAMES) {
                let res = decoder
                    .push_access_unit(&frame)
                    .expect("synthetic SPX E-AC-3 frame should decode");
                assert_eq!(res.pcm.fullband_channels.len(), 1);
                assert_eq!(res.pcm.fullband_channels[0].len(), 256);
                all_samples.extend_from_slice(&res.pcm.fullband_channels[0]);
            }

            let mut high_band_power = 0.0f64;
            let mut windows = 0usize;
            let start = WARMUP_FRAMES * 256;
            let mut offset = start;
            while offset + FFT_LEN <= all_samples.len() {
                let mut buf: Vec<Complex<f32>> = (0..FFT_LEN)
                    .map(|k| {
                        let w = 0.5
                            * (1.0
                                - (2.0 * std::f32::consts::PI * k as f32 / FFT_LEN as f32).cos());
                        Complex::new(all_samples[offset + k] * w, 0.0)
                    })
                    .collect();
                fft.process(&mut buf);
                for bin in 97..205 {
                    high_band_power += f64::from(buf[bin].norm_sqr());
                }
                windows += 1;
                offset += 256;
            }
            assert!(windows > 0);
            (high_band_power / windows as f64, all_samples)
        };

        let (control_power, control_pcm) = measure_high_band_energy(31);
        assert!(
            control_power > 1e-6,
            "control spxblnd=31 must have non-trivial high-band energy, got {control_power}"
        );

        for spxblnd in [0u8, 8, 16, 31] {
            let (power, pcm_run_1) = measure_high_band_energy(spxblnd);
            let db_diff = 10.0 * (power / control_power).log10();
            assert!(
                db_diff.abs() < 0.75,
                "PcmDecoder spxblnd={spxblnd}: high-band energy diff {db_diff:.3} dB vs spxblnd=31 control exceeds +/-0.75 dB"
            );

            // Deterministic repeatability across fresh and reset PcmDecoder instances.
            let (_, pcm_run_2) = measure_high_band_energy(spxblnd);
            assert_eq!(
                pcm_run_1.len(),
                pcm_run_2.len(),
                "spxblnd={spxblnd} PCM length mismatch"
            );
            assert!(
                pcm_run_1
                    .iter()
                    .zip(pcm_run_2.iter())
                    .all(|(a, b)| a.to_bits() == b.to_bits()),
                "spxblnd={spxblnd} PcmDecoder output must be bit-identical across runs"
            );

            let frame = build_single_block_spx_eac3_frame(spxblnd);
            let mut reset_decoder = crate::PcmDecoder::new();
            let first = reset_decoder
                .push_access_unit(&frame)
                .expect("first decode")
                .pcm
                .fullband_channels[0]
                .clone();
            let _ = reset_decoder
                .push_access_unit(&frame)
                .expect("second decode");
            reset_decoder.reset();
            let after_reset = reset_decoder
                .push_access_unit(&frame)
                .expect("post-reset decode")
                .pcm
                .fullband_channels[0]
                .clone();
            assert!(
                first
                    .iter()
                    .zip(after_reset.iter())
                    .all(|(a, b)| a.to_bits() == b.to_bits()),
                "spxblnd={spxblnd} PcmDecoder::reset must reseed SPX PRNG deterministically"
            );
        }

        // Sanity check control run is non-silent.
        assert!(control_pcm.iter().any(|&s| s.abs() > 1e-4));
    }

    /// The coupled subband range is [cplbegf, cplendf + 3), so `cplendf <
    /// cplbegf` alone is a legal high-band coupling configuration (BD-style
    /// DD+ 7.1 cores encode e.g. cplbegf=13/cplendf=12 on nearly every
    /// frame). Rejecting it desyncs the whole remaining block syntax.
    #[test]
    fn legacy_coupling_accepts_high_band_range() {
        let fullband_channels = 5usize;
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre
        push_bits(&mut bits, 1, 1); // cplinu
        push_bits(&mut bits, 0b11111, 5); // chincpl, all coupled
        push_bits(&mut bits, 13, 4); // cplbegf
        push_bits(&mut bits, 12, 4); // cplendf -> ncplsubnd = 2
        push_bits(&mut bits, 1, 1); // cplbndstrc for band 1
        let bytes = bits_to_bytes(&bits, 4);

        let mut reader = super::BitReader::new(&bytes);
        let mut audio_frame = super::legacy_ac3_audio_frame_info(0, fullband_channels, true);
        let mut state = BlockSyntaxState::new(fullband_channels, true, 0);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            0,
            7,
            fullband_channels,
            &mut audio_frame,
            &mut state,
        )
        .expect("high-band coupling range must parse");
        assert!(audio_frame.coupling_in_use[0]);
        assert_eq!(state.ncplsubnd, 2);
        assert_eq!(state.ncplbnd, 1); // band 1 folded into band 0
        assert_eq!(reader.position(), 16); // every strategy bit consumed
    }

    /// Legacy AC-3 transmits cplstre/cplinu in every audblk regardless of
    /// acmod — mono included. Skipping the bits desyncs the whole block
    /// (real-world mono BD tracks then fail every frame).
    #[test]
    fn legacy_coupling_reads_strategy_bits_in_mono() {
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre
        push_bits(&mut bits, 0, 1); // cplinu = 0 (mandatory in mono)
        let bytes = bits_to_bytes(&bits, 1);

        let mut reader = super::BitReader::new(&bytes);
        let mut audio_frame = super::legacy_ac3_audio_frame_info(0, 1, false);
        let mut state = BlockSyntaxState::new(1, false, 0);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            0,
            1,
            1,
            &mut audio_frame,
            &mut state,
        )
        .expect("mono coupling strategy bits must parse");
        assert!(!audio_frame.coupling_in_use[0]);
        assert_eq!(reader.position(), 2); // cplstre + cplinu consumed

        // cplinu=1 with fewer than two full-bandwidth channels is invalid data.
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre
        push_bits(&mut bits, 1, 1); // cplinu = 1
        let bytes = bits_to_bytes(&bits, 1);
        let mut reader = super::BitReader::new(&bytes);
        let mut audio_frame = super::legacy_ac3_audio_frame_info(0, 1, false);
        let mut state = BlockSyntaxState::new(1, false, 0);
        let err = super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            0,
            1,
            1,
            &mut audio_frame,
            &mut state,
        )
        .expect_err("coupling in mono must be rejected");
        assert!(matches!(err, ParseError::InvalidHeader("cpl-mono")));
    }

    /// An empty coupling range is a hard parse error: silently clearing
    /// coupling and returning Ok would leave the reader misaligned for every
    /// field after cplbndstrc.
    #[test]
    fn legacy_coupling_rejects_empty_range() {
        let fullband_channels = 5usize;
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre
        push_bits(&mut bits, 1, 1); // cplinu
        push_bits(&mut bits, 0b11111, 5); // chincpl
        push_bits(&mut bits, 15, 4); // cplbegf
        push_bits(&mut bits, 0, 4); // cplendf -> ncplsubnd would be -12
        let bytes = bits_to_bytes(&bits, 4);

        let mut reader = super::BitReader::new(&bytes);
        let mut audio_frame = super::legacy_ac3_audio_frame_info(0, fullband_channels, true);
        let mut state = BlockSyntaxState::new(fullband_channels, true, 0);
        let err = super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            0,
            7,
            fullband_channels,
            &mut audio_frame,
            &mut state,
        )
        .expect_err("empty coupling range must be rejected");
        assert!(matches!(err, ParseError::InvalidHeader("cpl-band-range")));
    }

    #[test]
    fn read_rematrixing_clears_bands_outside_stereo_and_preserves_stereo_reuse() {
        let audio_frame = single_block_audio_frame(2, false);
        let mut state = BlockSyntaxState::new(2, false, 0);

        // E-AC-3 block 0 in 2/0 stereo reads 4 rematrixing flags unconditionally.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0b1011, 4);
        let bytes = bits_to_bytes(&bits, 1);
        let mut reader = super::BitReader::new(&bytes);
        super::read_rematrixing(&mut reader, 0, 2, true, &audio_frame, &mut state)
            .expect("2/0 stereo block 0 rematrixing should parse");
        assert_eq!(state.num_rematrixing_bands, 4);
        assert_eq!(state.rematrixing_flags, [true, false, true, true]);
        assert_eq!(reader.position(), 4);

        // Subsequent 2/0 block with strategy=0 reuses prior bands and flags.
        let reuse_bytes = [0u8; 1];
        let mut reader = super::BitReader::new(&reuse_bytes);
        super::read_rematrixing(&mut reader, 1, 2, true, &audio_frame, &mut state)
            .expect("2/0 stereo block 1 reuse should parse");
        assert_eq!(state.num_rematrixing_bands, 4);
        assert_eq!(state.rematrixing_flags, [true, false, true, true]);
        assert_eq!(reader.position(), 1);

        // Transitioning to 1+1 dual-mono (acmod == 0) must clear stale bands without reading bits.
        let mut reader = super::BitReader::new(&reuse_bytes);
        super::read_rematrixing(&mut reader, 0, 0, true, &audio_frame, &mut state)
            .expect("1+1 dual-mono rematrixing should clear bands");
        assert_eq!(state.num_rematrixing_bands, 0);
        assert_eq!(reader.position(), 0);

        // Legacy AC-3 non-stereo mode must also clear stale bands without reading bits.
        state.num_rematrixing_bands = 4;
        let mut reader = super::BitReader::new(&reuse_bytes);
        super::read_rematrixing(&mut reader, 0, 0, false, &audio_frame, &mut state)
            .expect("legacy AC-3 1+1 rematrixing should clear bands");
        assert_eq!(state.num_rematrixing_bands, 0);
        assert_eq!(reader.position(), 0);
    }

    #[test]
    fn core_decode_state_reconfigure_resets_on_channel_mode_change() {
        let mut core = CoreDecodeState::default();
        core.reconfigure(2, 2, false, 0);
        {
            let syntax = core
                .block_syntax
                .as_mut()
                .expect("block_syntax initialized");
            syntax.num_rematrixing_bands = 4;
            syntax.rematrixing_flags = [true; 4];
        }

        // Same channel_mode, channel count, LFE, and sample rate preserves state.
        core.reconfigure(2, 2, false, 0);
        assert_eq!(
            core.block_syntax
                .as_ref()
                .expect("block_syntax preserved")
                .num_rematrixing_bands,
            4
        );

        // Same fullband channel count (2) but channel_mode 2 (2/0) -> 0 (1+1) must reset.
        core.reconfigure(0, 2, false, 0);
        let syntax = core.block_syntax.as_ref().expect("block_syntax reset");
        assert_eq!(syntax.num_rematrixing_bands, 0);
        assert_eq!(syntax.rematrixing_flags, [false; 4]);
        assert_eq!(core.channel_mode, Some(0));

        // Other same-channel-count transitions (3/0 -> 2/1 and 3/1 -> 2/2) also reset.
        core.reconfigure(3, 3, false, 0);
        core.block_syntax.as_mut().unwrap().num_rematrixing_bands = 2;
        core.reconfigure(4, 3, false, 0);
        assert_eq!(core.block_syntax.as_ref().unwrap().num_rematrixing_bands, 0);

        core.reconfigure(5, 4, false, 0);
        core.block_syntax.as_mut().unwrap().num_rematrixing_bands = 3;
        core.reconfigure(6, 4, false, 0);
        assert_eq!(core.block_syntax.as_ref().unwrap().num_rematrixing_bands, 0);

        core.reset();
        assert_eq!(core.channel_mode, None);
    }

    /// Build a minimal, valid 1-block 2-channel E-AC-3 independent syncframe
    /// (acmod 2 = 2/0 stereo or acmod 0 = 1+1 dual-mono) with optional active
    /// Ch0 spectral energy in the rematrixing range and completely silent Ch1.
    fn build_two_channel_eac3_frame(
        channel_mode: u8,
        rematrix_flags: [bool; 4],
        ch0_active: bool,
    ) -> Vec<u8> {
        const FRAME_SIZE: usize = 256;
        let mut bits = Vec::new();
        let frmsiz = ((FRAME_SIZE / 2) - 1) as u32;
        let volume_programs = if channel_mode == 0 { 2 } else { 1 };

        // Syncframe header
        push_bits(&mut bits, 0x0B77, 16); // syncword
        push_bits(&mut bits, 0, 2); // strmtyp = Independent
        push_bits(&mut bits, 0, 3); // substreamid = 0
        push_bits(&mut bits, frmsiz, 11);
        push_bits(&mut bits, 0, 2); // fscod = 48 kHz
        push_bits(&mut bits, 0, 2); // numblkscod = 0 (1 block)
        push_bits(&mut bits, channel_mode as u32, 3); // acmod
        push_bits(&mut bits, 0, 1); // lfeon = false
        push_bits(&mut bits, 16, 5); // bsid = 16 (E-AC-3)
        for _ in 0..volume_programs {
            push_bits(&mut bits, 31, 5); // dialnorm = -31 dB
            push_bits(&mut bits, 0, 1); // compre = false
        }
        push_bits(&mut bits, 0, 1); // mixmdate = false
        push_bits(&mut bits, 0, 1); // infomdate = false
        push_bits(&mut bits, 0, 1); // convsync (present when Independent && num_blocks != 6)
        push_bits(&mut bits, 0, 1); // addbsie = false

        // Audio frame header (num_blocks == 1 -> embedded exponent strategies, no AHT)
        push_bits(&mut bits, 2, 2); // snroffststr = 2 (block-level per-channel SNR offset)
        push_bits(&mut bits, 0, 1); // transproce = false
        push_bits(&mut bits, 0, 1); // blkswe = false
        push_bits(&mut bits, 1, 1); // dithflage = true (explicitly disable dither per channel)
        push_bits(&mut bits, 0, 1); // bamode = false
        push_bits(&mut bits, 0, 1); // frmfgaincode = false
        push_bits(&mut bits, 0, 1); // dbaflde = false
        push_bits(&mut bits, 0, 1); // skipflde = false
        push_bits(&mut bits, 0, 1); // spxattene = false
        if channel_mode > 1 {
            push_bits(&mut bits, 0, 1); // cplinu[0] = false
        }
        // Embedded exponent strategies for block 0: D45 (3) for both channels
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 0, 1); // convexpstre = false

        // Audio block 0
        push_bits(&mut bits, 0, 1); // dithflag[0] = false
        push_bits(&mut bits, 0, 1); // dithflag[1] = false
        for _ in 0..volume_programs {
            push_bits(&mut bits, 0, 1); // dynrnge = false
        }
        push_bits(&mut bits, 0, 1); // spxinu = false (block 0 implies spxstre)
        if channel_mode == 2 {
            // E-AC-3 block 0 always transmits 4 rematrixing flags when not coupled/SPX
            for flag in rematrix_flags {
                push_bits(&mut bits, u32::from(flag), 1);
            }
        }

        // Exponents: chbwcod for all channels first (0 -> end_mantissa = 73,
        // covering rematrixing bins 13..73), followed by per-channel exponents.
        push_bits(&mut bits, 0, 6); // chbwcod[0] = 0
        push_bits(&mut bits, 0, 6); // chbwcod[1] = 0
        let groups =
            super::grouped_exponent_count(73, ExpStrategy::D45).expect("D45 exponent groups");
        // Ch0
        if ch0_active {
            push_bits(&mut bits, 0, 4); // absexp = 0 (strongest level)
            for _ in 0..groups {
                push_bits(&mut bits, 62, 7); // deltas (0, 0, 0) -> all exponents stay 0
            }
        } else {
            push_bits(&mut bits, 15, 4); // absexp = 15 (minimum level)
            for _ in 0..groups {
                push_bits(&mut bits, 124, 7); // deltas (+2, +2, +2) -> saturate at 24
            }
        }
        push_bits(&mut bits, 0, 2); // gainrng[0]

        // Ch1: always silent (zero BAP via csnroffst=0, fsnroffst[1]=0)
        push_bits(&mut bits, 15, 4); // absexp = 15
        for _ in 0..groups {
            push_bits(&mut bits, 124, 7); // deltas (+2, +2, +2) -> saturate at 24
        }
        push_bits(&mut bits, 0, 2); // gainrng[1]

        // Block-level SNR offsets (snroffststr == 2)
        push_bits(&mut bits, 1, 1); // snroffste = true
        push_bits(&mut bits, 15, 6); // csnroffst = 15 -> Ch0 (fsnr=15) active, Ch1 (fsnr=0) zero BAP
        push_bits(&mut bits, if ch0_active { 15 } else { 0 }, 4); // fsnroffst[0]
        push_bits(&mut bits, 0, 4); // fsnroffst[1]

        // Independent frame convsnroffste = false
        push_bits(&mut bits, 0, 1);

        // Fill remaining mantissa bits with a deterministic non-zero pattern so active
        // Ch0 bins decode to a strong non-zero waveform while zero-BAP Ch1 stays silent.
        let mut bytes = bits_to_bytes(&bits, FRAME_SIZE);
        let mantissa_byte_start = bits.len().div_ceil(8);
        for (idx, byte) in bytes[mantissa_byte_start..FRAME_SIZE.saturating_sub(2)]
            .iter_mut()
            .enumerate()
        {
            *byte = if idx % 2 == 0 { 0x5A } else { 0x3C };
        }
        bytes
    }

    #[test]
    fn persistent_pcm_decoder_isolates_dual_mono_channels_after_stereo_rematrixing() {
        let stereo_frame = build_two_channel_eac3_frame(2, [true; 4], true);
        let dual_mono_frame = build_two_channel_eac3_frame(0, [false; 4], true);

        // First confirm that normal 2/0 stereo rematrixing still mixes Ch0 into Ch1
        // (L' = c0 + c1, R' = c0 - c1) when rematrixing flags are active.
        let mut persistent = crate::PcmDecoder::new();
        let stereo_out = persistent
            .push_access_unit(&stereo_frame)
            .expect("2/0 stereo frame should decode");
        let stereo_ch0_peak = stereo_out.pcm.fullband_channels[0]
            .iter()
            .fold(0.0f32, |acc, s| acc.max(s.abs()));
        let stereo_ch1_peak = stereo_out.pcm.fullband_channels[1]
            .iter()
            .fold(0.0f32, |acc, s| acc.max(s.abs()));
        assert!(
            stereo_ch0_peak > 1e-3,
            "2/0 stereo Ch0 should carry active signal, got peak {stereo_ch0_peak}"
        );
        assert!(
            stereo_ch1_peak > 1e-3,
            "2/0 stereo rematrixing should reconstruct Ch1 from sum/diff, got peak {stereo_ch1_peak}"
        );

        // Now transition the same persistent PcmDecoder to 1+1 dual-mono (acmod == 0)
        // with an isolated Ch0 signal and silent Ch1, and compare against a fresh decoder.
        let persistent_dm = persistent
            .push_access_unit(&dual_mono_frame)
            .expect("1+1 dual-mono frame should decode in persistent decoder");
        let mut fresh = crate::PcmDecoder::new();
        let fresh_dm = fresh
            .push_access_unit(&dual_mono_frame)
            .expect("1+1 dual-mono frame should decode in fresh decoder");

        let dm_ch0_peak = persistent_dm.pcm.fullband_channels[0]
            .iter()
            .fold(0.0f32, |acc, s| acc.max(s.abs()));
        let dm_ch1_peak = persistent_dm.pcm.fullband_channels[1]
            .iter()
            .fold(0.0f32, |acc, s| acc.max(s.abs()));

        assert!(
            dm_ch0_peak > 1e-3,
            "1+1 dual-mono Ch0 should preserve isolated tone, got peak {dm_ch0_peak}"
        );
        assert_eq!(
            dm_ch1_peak, 0.0,
            "1+1 dual-mono Ch1 must remain silent with zero cross-channel leakage, got peak {dm_ch1_peak}"
        );
        assert_eq!(
            persistent_dm.pcm.fullband_channels, fresh_dm.pcm.fullband_channels,
            "persistent decoder 1+1 output must match fresh control decoder bit-for-bit"
        );
    }

    fn push_constant_channel_exponents(
        bits: &mut Vec<bool>,
        strategy: ExpStrategy,
        end_mantissa: usize,
        exponent: u32,
    ) {
        let groups = super::grouped_exponent_count(end_mantissa, strategy)
            .expect("channel exponent group count");
        push_bits(bits, exponent, 4);
        // 62 = 2*25 + 2*5 + 2 -> delta [0, 0, 0]
        for _ in 0..groups {
            push_bits(bits, 62, 7);
        }
        push_bits(bits, 0, 2);
    }

    fn push_constant_coupling_exponents(
        bits: &mut Vec<bool>,
        strategy: ExpStrategy,
        start_mantissa: usize,
        end_mantissa: usize,
        cpl_abs_exp: u32,
    ) {
        let groups =
            super::grouped_exponent_count(end_mantissa.saturating_sub(start_mantissa), strategy)
                .expect("coupling exponent group count");
        // cplabsexp is shifted left by 1, so cpl_abs_exp=2 gives exponent=4.
        push_bits(bits, cpl_abs_exp, 4);
        for _ in 0..groups {
            push_bits(bits, 62, 7);
        }
    }

    fn build_mono_bap0_block_payload(
        dithflag: Option<bool>,
        chbwcod: u32,
        exponent: u32,
        include_lfe: bool,
    ) -> Vec<u8> {
        let mut bits = Vec::new();
        if let Some(flag) = dithflag {
            push_bits(&mut bits, u32::from(flag), 1);
        }
        push_bits(&mut bits, 0, 1); // dynrnge = 0
        push_bits(&mut bits, 0, 1); // spxinu = 0 (block 0 spxstre is implicit)
        push_bits(&mut bits, chbwcod, 6); // end_mantissa = (chbwcod + 12) * 3 + 37
        let end_mantissa = (chbwcod as usize + 12) * 3 + 37;
        push_constant_channel_exponents(&mut bits, ExpStrategy::D45, end_mantissa, exponent);
        if include_lfe {
            // LFE: 4-bit absolute exponent + two 7-bit groups (delta [0,0,0] = 62)
            push_bits(&mut bits, exponent, 4);
            push_bits(&mut bits, 62, 7);
            push_bits(&mut bits, 62, 7);
        }
        push_bits(&mut bits, 0, 1); // convsnroffste = 0
        push_bits(&mut bits, 0, 1); // skiple = 0
        bits_to_bytes(&bits, bits.len().div_ceil(8))
    }

    fn test_access_unit_info(
        frame_size: usize,
        channel_mode: u8,
        fullband_channels: u8,
        lfe_on: bool,
        audio_frame: AudioFrameInfo,
    ) -> AccessUnitInfo {
        AccessUnitInfo {
            frame_size,
            bitstream_id: 16,
            frame_type: FrameType::Independent,
            substreamid: 0,
            sample_rate: 48_000,
            num_blocks: 1,
            channel_mode,
            channels: fullband_channels + u8::from(lfe_on),
            fullband_channels,
            lfe_on,
            dependent_channel_map: None,
            dialogue_normalization: [-31, -31],
            heavy_compression_exists: [false, false],
            heavy_compression_word: [0, 0],
            addbsi_present: false,
            extension_type_a: false,
            complexity_index_type_a: 0,
            mixing_metadata_present: false,
            informational_metadata_present: false,
            addbsi_bytes: Vec::new(),
            body_start_bit_offset: 0,
            audio_frame,
            block_drc: Vec::new(),
            skip_fields: Vec::new(),
            trailing_aux_data: Vec::new(),
            aux_data: Vec::new(),
            aux_parse_status: super::AuxParseStatus::Disabled,
            emdf_source: EmdfSource::None,
            emdf_blocks: Vec::new(),
            emdf_block_count: 0,
            first_emdf_sync_offset: None,
        }
    }

    fn push_coupling_coords_bits(bits: &mut Vec<bool>, master_code: u32, bands: &[(u32, u32)]) {
        push_bits(bits, master_code, 2);
        for &(exp, mant) in bands {
            push_bits(bits, exp, 4);
            push_bits(bits, mant, 4);
        }
    }

    #[test]
    fn dithflag_injects_expected_a52_rms_and_respects_flag_and_default() {
        // 48 kHz mono E-AC-3 with bap == 0 and exp == 4 across 151 bins (chbwcod = 26).
        // Per ATSC A/52 §7.3.4 (bipolar uniform in [-1/sqrt(2), +1/sqrt(2)) * 2^-exp,
        // per-bin variance 1/6 * 2^-8 = 1/1536), expected steady-state post-IMDCT RMS is
        // sqrt(2 * 151 / (3 * 512)) = 0.443412 (-7.064 dBFS), matching FFmpeg libavcodec60
        // (0.443142 / -7.069 dBFS across 30,720 samples on an equivalent AC-3 fixture).
        const BLOCKS: usize = 32;
        const EXPECTED_RMS: f64 = 0.443_412_459_558_224_66;

        let decode_mono = |dithering_enabled: bool, dithflag: Option<bool>| -> Vec<f32> {
            let payload = build_mono_bap0_block_payload(dithflag, 26, 4, false);
            let mut audio_frame = single_block_audio_frame(1, false);
            audio_frame.dithering_enabled = dithering_enabled;
            let info = test_access_unit_info(payload.len(), 1, 1, false, audio_frame.clone());
            let mut state = BlockSyntaxState::new(1, false, 0);
            let mut imdct = vec![super::ImdctState::new()];
            let mut dither_rng = super::DitherRng::new();
            let mut out = Vec::with_capacity(BLOCKS * 256);

            for _ in 0..BLOCKS {
                let mut reader = super::BitReader::new(&payload);
                let mut channels = vec![vec![0.0f32; 256]];
                decode_block_core_pcm(
                    &mut reader,
                    0,
                    &info,
                    &mut audio_frame,
                    &mut state,
                    &mut imdct,
                    None,
                    &mut dither_rng,
                    &mut channels,
                    None,
                    None,
                )
                .expect("mono bap=0 block should decode");
                out.extend_from_slice(&channels[0]);
            }
            out
        };

        // 1. dithflage = 1, dithflag[0] = 1 -> steady-state RMS within ±0.5 dB of A/52 / FFmpeg reference.
        let dithered = decode_mono(true, Some(true));
        let steady = &dithered[256..];
        let rms = (steady.iter().map(|&s| (s as f64) * (s as f64)).sum::<f64>()
            / steady.len() as f64)
            .sqrt();
        let db_error = 20.0 * (rms / EXPECTED_RMS).log10();
        assert!(
            db_error.abs() <= 0.5,
            "expected RMS ~{EXPECTED_RMS:.6}, got {rms:.6} (error {db_error:+.3} dB)"
        );

        // 2. dithflage = 1, dithflag[0] = 0 -> exact silence.
        let muted = decode_mono(true, Some(false));
        assert!(muted.iter().all(|&s| s == 0.0));

        // 3. dithflage = 0 -> defaults to dithering enabled (matches dithflag = 1 bit-for-bit).
        let default_on = decode_mono(false, None);
        assert_eq!(default_on.len(), dithered.len());
        for (a, b) in default_on.iter().zip(&dithered) {
            assert_eq!(a.to_bits(), b.to_bits());
        }
    }

    #[test]
    fn coupled_bap_zero_bands_receive_uncorrelated_per_channel_dither() {
        const BLOCKS: usize = 8;
        let mut bits = Vec::new();
        // dithflag = [true, true, false]
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 1, 1);
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1); // dynrnge = 0
        push_bits(&mut bits, 0, 1); // spxinu = 0
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 1, 1); // chincpl[0]
        push_bits(&mut bits, 1, 1); // chincpl[1]
        push_bits(&mut bits, 1, 1); // chincpl[2]
        push_bits(&mut bits, 0, 4); // cplbegf = 0 (bin 37)
        push_bits(&mut bits, 0, 4); // cplendf = 0 (3 subbands -> bins 37..73)
        push_bits(&mut bits, 0, 1); // cplbndstrce = 0
        for _ in 0..3 {
            push_bits(&mut bits, 0, 2); // mstrcplco = 0
            for _ in 0..3 {
                push_bits(&mut bits, 0, 4); // cplcoexp = 0
                push_bits(&mut bits, 0, 4); // cplcomant = 0 -> gain = 1.0
            }
        }
        // Coupling exponents = 4 (cplabsexp = 2 -> 2 << 1 = 4) across bins 37..73.
        push_constant_coupling_exponents(&mut bits, ExpStrategy::D45, 37, 73, 2);
        // Baseband channel exponents = 15 (very quiet relative to coupled band) across bins 0..37.
        for _ in 0..3 {
            push_constant_channel_exponents(&mut bits, ExpStrategy::D45, 37, 15);
        }
        push_bits(&mut bits, 0, 1); // convsnroffste = 0
        push_bits(&mut bits, 0, 3); // cplfleak
        push_bits(&mut bits, 0, 3); // cplsleak
        push_bits(&mut bits, 0, 1); // skiple = 0
        let payload = bits_to_bytes(&bits, bits.len().div_ceil(8));

        let mut audio_frame = single_block_audio_frame(3, true);
        audio_frame.dithering_enabled = true;
        let info = test_access_unit_info(payload.len(), 3, 3, false, audio_frame.clone());
        let mut state = BlockSyntaxState::new(3, false, 0);
        let mut imdct = vec![
            super::ImdctState::new(),
            super::ImdctState::new(),
            super::ImdctState::new(),
        ];
        let mut dither_rng = super::DitherRng::new();
        let mut out: Vec<Vec<f32>> = (0..3).map(|_| Vec::with_capacity(BLOCKS * 256)).collect();

        for _ in 0..BLOCKS {
            let mut reader = super::BitReader::new(&payload);
            let mut channels = vec![vec![0.0f32; 256]; 3];
            // Reset first_cpl_coords so each block parses the same single-block payload.
            state.first_cpl_coords.fill(true);
            state.first_cpl_leak = true;
            decode_block_core_pcm(
                &mut reader,
                0,
                &info,
                &mut audio_frame,
                &mut state,
                &mut imdct,
                None,
                &mut dither_rng,
                &mut channels,
                None,
                None,
            )
            .expect("coupled bap=0 block should decode");
            for ch in 0..3 {
                out[ch].extend_from_slice(&channels[ch]);
            }
        }

        let ch0 = &out[0][256..];
        let ch1 = &out[1][256..];
        let ch2 = &out[2][256..];

        // Channel 2 has dithflag = 0 -> exact silence.
        assert!(ch2.iter().all(|&s| s == 0.0));

        // Channels 0 and 1 have dithflag = 1 -> non-trivial coupled dither and low cross-correlation.
        let energy0: f64 = ch0.iter().map(|&s| (s as f64) * (s as f64)).sum();
        let energy1: f64 = ch1.iter().map(|&s| (s as f64) * (s as f64)).sum();
        let dot: f64 = ch0
            .iter()
            .zip(ch1)
            .map(|(&a, &b)| (a as f64) * (b as f64))
            .sum();
        let rms0 = (energy0 / ch0.len() as f64).sqrt();
        let rms1 = (energy1 / ch1.len() as f64).sqrt();
        assert!(
            rms0 > 0.1 && rms1 > 0.1,
            "expected dither energy, got rms0={rms0}, rms1={rms1}"
        );
        let corr = dot / (energy0 * energy1).sqrt();
        assert!(
            corr.abs() < 0.25,
            "expected uncorrelated coupled dither across channels, got corr={corr:.4}"
        );
    }

    #[test]
    fn lfe_channel_never_receives_dither() {
        let payload = build_mono_bap0_block_payload(None, 26, 4, true);
        let mut audio_frame = single_block_audio_frame(1, false);
        audio_frame.dithering_enabled = false; // dithflage == 0 -> fullband dithering enabled
        audio_frame.lfe_exponent_strategy = vec![true];
        let info = test_access_unit_info(payload.len(), 1, 1, true, audio_frame.clone());
        let mut state = BlockSyntaxState::new(1, true, 0);
        let mut imdct = vec![super::ImdctState::new()];
        let mut lfe_imdct = super::ImdctState::new();
        let mut dither_rng = super::DitherRng::new();
        let mut fullband = vec![vec![0.0f32; 256]];
        let mut lfe = vec![1.0f32; 256];

        let mut reader = super::BitReader::new(&payload);
        decode_block_core_pcm(
            &mut reader,
            0,
            &info,
            &mut audio_frame,
            &mut state,
            &mut imdct,
            Some(&mut lfe_imdct),
            &mut dither_rng,
            &mut fullband,
            Some(&mut lfe),
            None,
        )
        .expect("mono+LFE block should decode");

        assert!(fullband[0].iter().any(|&s| s != 0.0));
        assert!(lfe.iter().all(|&s| s == 0.0));
    }

    #[test]
    fn eac3_stereo_coupling_phase_flags_set_absolute_sign_and_clear_on_disable() {
        let mut audio_frame = single_block_audio_frame(2, true);
        audio_frame.coupling_strategy_updates = vec![true, false, false, false, false, true];
        audio_frame.coupling_in_use = vec![true; 6];
        let mut state = BlockSyntaxState::new(2, false, 0);

        let left_mag_0 = super::decode_coupling_coordinate(2, 4, 0);
        let left_mag_1 = super::decode_coupling_coordinate(3, 6, 0);
        let right_mag_0 = super::decode_coupling_coordinate(1, 8, 0);
        let right_mag_1 = super::decode_coupling_coordinate(2, 10, 0);
        let left_new_0 = super::decode_coupling_coordinate(4, 2, 0);
        let left_new_1 = super::decode_coupling_coordinate(5, 1, 0);

        // Block 0: cplstre=1, cplinu=1, ecplinu=0, phsflginu=1, cplbegf=0, cplendf=0 (3 subbands),
        // custom cplbndstrc = [band1=0, band2=1] -> 2 coupling bands.
        // First block forces cplcoe=[1, 1]; phsflg=[1, 0].
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 1, 1); // phsflginu = 1
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 0, 4); // cplendf = 0 -> ncplsubnd = 3
        push_bits(&mut bits, 1, 1); // cplbndstrce = 1
        push_bits(&mut bits, 0, 1); // band 1: new band
        push_bits(&mut bits, 1, 1); // band 2: merged into band 1 -> ncplbnd = 2
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]); // left
        push_coupling_coords_bits(&mut bits, 0, &[(1, 8), (2, 10)]); // right
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 0, 2, 2, &audio_frame, &mut state)
            .expect("block 0 strategy should parse");
        super::read_coupling_coordinates(&mut reader, 0, 2, 2, &audio_frame, &mut state)
            .expect("block 0 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[0][0], left_mag_0);
        assert_eq!(state.coupling_coordinates[0][1], left_mag_1);
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 1: cplcoe=[1, 0], phsflg=[1, 1] -> band 0 stays negative (no double-negation),
        // band 1 becomes negative.
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(4, 2), (5, 1)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 1, 1); // phsflg[1] = 1
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_coordinates(&mut reader, 1, 2, 2, &audio_frame, &mut state)
            .expect("block 1 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[0][0], left_new_0);
        assert_eq!(state.coupling_coordinates[0][1], left_new_1);
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], -right_mag_1);

        // Block 2: cplcoe=[1, 0], phsflg=[0, 0] -> both bands clear back to positive.
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 0, 1); // phsflg[0] = 0
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_coordinates(&mut reader, 2, 2, 2, &audio_frame, &mut state)
            .expect("block 2 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[1][0], right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 3: cplcoe=[1, 0], phsflg=[1, 0] -> band 0 negative, band 1 positive.
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_coordinates(&mut reader, 3, 2, 2, &audio_frame, &mut state)
            .expect("block 3 coords should parse");
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 4: cplcoe=[0, 0] -> no phsflg bits read, prior signs persist.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // cplcoe[0] = 0
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        let bytes = bits_to_bytes(&bits, 1);
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_coordinates(&mut reader, 4, 2, 2, &audio_frame, &mut state)
            .expect("block 4 coords should parse");
        assert_eq!(reader.position(), 2);
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        let coupling_coeffs = [1.0f32; 256];
        let mut right_coeffs = [0.0f32; 256];
        let mut dither_rng = super::DitherRng::new();
        super::apply_standard_coupling(
            &state,
            1,
            &mut right_coeffs,
            &coupling_coeffs,
            false,
            &mut dither_rng,
        );
        assert_eq!(right_coeffs[37], -right_mag_0);
        assert_eq!(right_coeffs[49], right_mag_1);

        // Block 5: strategy update disables phsflginu without refreshing right-channel coords.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 0, 4); // cplendf = 0
        push_bits(&mut bits, 0, 1); // cplbndstrce = 0 (reuse prior band structure)
        push_bits(&mut bits, 0, 1); // cplcoe[0] = 0
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 5, 2, 2, &audio_frame, &mut state)
            .expect("block 5 strategy should parse");
        super::read_coupling_coordinates(&mut reader, 5, 2, 2, &audio_frame, &mut state)
            .expect("block 5 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert!(!state.phsflginu);
        assert_eq!(state.coupling_coordinates[1][0], right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        super::apply_standard_coupling(
            &state,
            1,
            &mut right_coeffs,
            &coupling_coeffs,
            false,
            &mut dither_rng,
        );
        assert_eq!(right_coeffs[37], right_mag_0);
        assert_eq!(right_coeffs[49], right_mag_1);
    }

    #[test]
    fn legacy_ac3_stereo_coupling_phase_flags_set_absolute_sign_and_clear_on_disable() {
        let mut audio_frame = super::legacy_ac3_audio_frame_info(0, 2, false);
        let mut state = BlockSyntaxState::new(2, false, 0);

        let right_mag_0 = super::decode_coupling_coordinate(1, 8, 0);
        let right_mag_1 = super::decode_coupling_coordinate(2, 10, 0);

        // Block 0: cplstre=1, cplinu=1, chincpl=[1, 1], phsflginu=1, cplbegf=0, cplendf=0,
        // cplbndstrc=[0, 1] -> 2 bands; cplcoe=[1, 1]; phsflg=[1, 0].
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre = 1
        push_bits(&mut bits, 1, 1); // cplinu = 1
        push_bits(&mut bits, 0b11, 2); // chincpl = [1, 1]
        push_bits(&mut bits, 1, 1); // phsflginu = 1
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 0, 4); // cplendf = 0 -> ncplsubnd = 3
        push_bits(&mut bits, 0, 1); // band 1: new band
        push_bits(&mut bits, 1, 1); // band 2: merged -> ncplbnd = 2
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]);
        push_bits(&mut bits, 1, 1); // cplcoe[1] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(1, 8), (2, 10)]);
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            0,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 0 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 0, 2, 2, &audio_frame, &mut state)
            .expect("block 0 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 1: cplstre=0, cplcoe=[1, 0], phsflg=[1, 1] -> band 0 stays negative,
        // band 1 becomes negative.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // cplstre = 0
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(4, 2), (5, 1)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 1, 1); // phsflg[1] = 1
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            1,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 1 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 1, 2, 2, &audio_frame, &mut state)
            .expect("block 1 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], -right_mag_1);

        // Block 2: cplstre=0, cplcoe=[1, 0], phsflg=[0, 0] -> both bands clear back to positive.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // cplstre = 0
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 0, 1); // phsflg[0] = 0
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            2,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 2 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 2, 2, 2, &audio_frame, &mut state)
            .expect("block 2 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.coupling_coordinates[1][0], right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 3: cplstre=0, cplcoe=[1, 0], phsflg=[1, 0] -> band 0 negative, band 1 positive.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // cplstre = 0
        push_bits(&mut bits, 1, 1); // cplcoe[0] = 1
        push_coupling_coords_bits(&mut bits, 0, &[(2, 4), (3, 6)]);
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        push_bits(&mut bits, 1, 1); // phsflg[0] = 1
        push_bits(&mut bits, 0, 1); // phsflg[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            3,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 3 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 3, 2, 2, &audio_frame, &mut state)
            .expect("block 3 coords should parse");
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        // Block 4: cplstre=0, cplcoe=[0, 0] -> no phsflg bits read, prior signs persist.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // cplstre = 0
        push_bits(&mut bits, 0, 1); // cplcoe[0] = 0
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        let bytes = bits_to_bytes(&bits, 1);
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            4,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 4 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 4, 2, 2, &audio_frame, &mut state)
            .expect("block 4 coords should parse");
        assert_eq!(reader.position(), 3);
        assert_eq!(state.coupling_coordinates[1][0], -right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        let coupling_coeffs = [1.0f32; 256];
        let mut right_coeffs = [0.0f32; 256];
        let mut dither_rng = super::DitherRng::new();
        super::apply_standard_coupling(
            &state,
            1,
            &mut right_coeffs,
            &coupling_coeffs,
            false,
            &mut dither_rng,
        );
        assert_eq!(right_coeffs[37], -right_mag_0);
        assert_eq!(right_coeffs[49], right_mag_1);

        // Block 5: strategy update turns phsflginu off without refreshing right-channel coords.
        let mut bits = Vec::new();
        push_bits(&mut bits, 1, 1); // cplstre = 1
        push_bits(&mut bits, 1, 1); // cplinu = 1
        push_bits(&mut bits, 0b11, 2); // chincpl = [1, 1]
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 0, 4); // cplendf = 0
        push_bits(&mut bits, 0, 1); // band 1: new band
        push_bits(&mut bits, 1, 1); // band 2: merged -> ncplbnd = 2
        push_bits(&mut bits, 0, 1); // cplcoe[0] = 0
        push_bits(&mut bits, 0, 1); // cplcoe[1] = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_legacy_ac3_coupling_strategy(
            &mut reader,
            5,
            2,
            2,
            &mut audio_frame,
            &mut state,
        )
        .expect("block 5 strategy should parse");
        super::read_legacy_ac3_coupling_coordinates(&mut reader, 5, 2, 2, &audio_frame, &mut state)
            .expect("block 5 coords should parse");
        assert_eq!(reader.position(), bits.len());
        assert!(!state.phsflginu);
        assert_eq!(state.coupling_coordinates[1][0], right_mag_0);
        assert_eq!(state.coupling_coordinates[1][1], right_mag_1);

        super::apply_standard_coupling(
            &state,
            1,
            &mut right_coeffs,
            &coupling_coeffs,
            false,
            &mut dither_rng,
        );
        assert_eq!(right_coeffs[37], right_mag_0);
        assert_eq!(right_coeffs[49], right_mag_1);
    }

    #[test]
    fn decode_coupling_coordinate_matches_a52_normal_subnormal_and_negative_shift() {
        // Subnormal continuity across all master_coord values:
        // (15, 15, m) = 15 * 2^(-16 - m) sits 1 LSB below (14, 0, m) = 16 * 2^(-16 - m).
        for master_coord in [0, 3, 6, 9] {
            let subnormal_max = super::decode_coupling_coordinate(15, 15, master_coord);
            let normal_min = super::decode_coupling_coordinate(14, 0, master_coord);
            assert_eq!(subnormal_max, 15.0 * 2.0_f32.powi(-16 - master_coord));
            assert_eq!(normal_min, 16.0 * 2.0_f32.powi(-16 - master_coord));
            assert!(subnormal_max < normal_min);
            assert_eq!(subnormal_max / normal_min, 15.0 / 16.0);

            // Exact positive zero for subnormal mantissa == 0.
            let zero = super::decode_coupling_coordinate(15, 0, master_coord);
            assert_eq!(zero.to_bits(), 0.0_f32.to_bits());
        }

        // Negative-shift preservation: previously base >> 8 collapsed (14, 0, 9) to 0.0.
        assert_eq!(
            super::decode_coupling_coordinate(14, 0, 9),
            2.0_f32.powi(-21)
        );
        // Smallest positive subnormal coordinate: (15, 1, 9) = 2^-25.
        assert_eq!(
            super::decode_coupling_coordinate(15, 1, 9),
            2.0_f32.powi(-25)
        );

        // Full 4-bit mantissa resolution under negative shift: (10, 0..=15, 9).
        let mut prev = 0.0_f32;
        for mantissa in 0..16 {
            let coord = super::decode_coupling_coordinate(10, mantissa, 9);
            let expected = (mantissa + 16) as f32 * 2.0_f32.powi(-21);
            assert_eq!(coord, expected);
            assert!(coord > prev);
            prev = coord;
        }

        // Exact bit-for-bit compatibility with the prior integer-shift formula for all
        // normal coordinates with shift >= 0.
        for master_coord in [0, 3, 6, 9] {
            for exponent in 0..15 {
                let shift = 15 - exponent - master_coord;
                if shift < 0 {
                    continue;
                }
                for mantissa in 0..16 {
                    let expected = ((mantissa + 16) << shift) as f32 / 131_072.0;
                    let actual =
                        super::decode_coupling_coordinate(exponent, mantissa, master_coord);
                    assert_eq!(actual.to_bits(), expected.to_bits());
                }
            }
        }
    }

    fn build_coupled_stereo_eac3_frame(
        master_coord_code: u32,
        exponent: u32,
        mantissa: u32,
    ) -> Vec<u8> {
        const FRAME_SIZE: usize = 256;
        let mut bits = Vec::new();
        let frmsiz = ((FRAME_SIZE / 2) - 1) as u32;

        // Syncframe header: 1-block 48 kHz 2/0 stereo independent E-AC-3 frame.
        push_bits(&mut bits, 0x0B77, 16); // syncword
        push_bits(&mut bits, 0, 2); // strmtyp = Independent
        push_bits(&mut bits, 0, 3); // substreamid = 0
        push_bits(&mut bits, frmsiz, 11);
        push_bits(&mut bits, 0, 2); // fscod = 48 kHz
        push_bits(&mut bits, 0, 2); // numblkscod = 0 (1 block)
        push_bits(&mut bits, 2, 3); // acmod = 2 (2/0 stereo)
        push_bits(&mut bits, 0, 1); // lfeon = false
        push_bits(&mut bits, 16, 5); // bsid = 16 (E-AC-3)
        push_bits(&mut bits, 31, 5); // dialnorm = -31 dB
        push_bits(&mut bits, 0, 1); // compre = false
        push_bits(&mut bits, 0, 1); // mixmdate = false
        push_bits(&mut bits, 0, 1); // infomdate = false
        push_bits(&mut bits, 0, 1); // convsync = false
        push_bits(&mut bits, 0, 1); // addbsie = false

        // Audio frame header.
        push_bits(&mut bits, 2, 2); // snroffststr = 2 (block-level per-channel SNR offset)
        push_bits(&mut bits, 0, 1); // transproce = false
        push_bits(&mut bits, 0, 1); // blkswe = false
        push_bits(&mut bits, 1, 1); // dithflage = true
        push_bits(&mut bits, 0, 1); // bamode = false
        push_bits(&mut bits, 0, 1); // frmfgaincode = false
        push_bits(&mut bits, 0, 1); // dbaflde = false
        push_bits(&mut bits, 0, 1); // skipflde = false
        push_bits(&mut bits, 0, 1); // spxattene = false
        push_bits(&mut bits, 1, 1); // cplinu[0] = true
        // Embedded exponent strategies for block 0: cpl=D45, ch0=D45, ch1=D45.
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 0, 1); // convexpstre = false

        // Audio block 0.
        push_bits(&mut bits, 0, 1); // dithflag[0] = false
        push_bits(&mut bits, 0, 1); // dithflag[1] = false
        push_bits(&mut bits, 0, 1); // dynrnge = false
        push_bits(&mut bits, 0, 1); // spxinu = false
        // Coupling strategy (cplstre=true implied on block 0 when cplinu=true).
        push_bits(&mut bits, 0, 1); // ecplinu = false
        push_bits(&mut bits, 0, 1); // phsflginu = false
        push_bits(&mut bits, 0, 4); // cplbegf = 0 (start bin 37)
        push_bits(&mut bits, 0, 4); // cplendf = 0 (end bin 73, 3 subbands)
        push_bits(&mut bits, 1, 1); // cplbndstrce = true
        push_bits(&mut bits, 1, 1); // band 1 merged
        push_bits(&mut bits, 1, 1); // band 2 merged -> ncplbnd = 1
        // Coupling coordinates for ch0 and ch1 (first block forces cplcoe=[true, true]).
        for _ in 0..2 {
            push_bits(&mut bits, master_coord_code, 2);
            push_bits(&mut bits, exponent, 4);
            push_bits(&mut bits, mantissa, 4);
        }
        // Rematrixing (stereo, block 0, coupling active -> 2 rematrix bands since cplbegf=0).
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);

        // Exponents: coupling channel active (absexp=0, deltas=0), ch0/ch1 silent below cplbegf.
        let cpl_groups = super::grouped_exponent_count(73 - 37, ExpStrategy::D45)
            .expect("D45 coupling exponent groups");
        push_bits(&mut bits, 0, 4); // cplabsexp = 0
        for _ in 0..cpl_groups {
            push_bits(&mut bits, 62, 7); // deltas (0, 0, 0)
        }
        let ch_groups =
            super::grouped_exponent_count(37, ExpStrategy::D45).expect("D45 channel groups");
        for _ in 0..2 {
            push_bits(&mut bits, 15, 4); // absexp = 15
            for _ in 0..ch_groups {
                push_bits(&mut bits, 124, 7); // saturate at 24
            }
            push_bits(&mut bits, 0, 2); // gainrng
        }

        // Block-level SNR offsets (snroffststr == 2): active coupling channel, silent ch0/ch1.
        push_bits(&mut bits, 1, 1); // snroffste = true
        push_bits(&mut bits, 15, 6); // csnroffst = 15
        push_bits(&mut bits, 15, 4); // cplfsnroffst = 15 (active)
        push_bits(&mut bits, 0, 4); // fsnroffst[0] = 0 (zero BAP)
        push_bits(&mut bits, 0, 4); // fsnroffst[1] = 0 (zero BAP)
        // Coupling leak info (first block).
        push_bits(&mut bits, 0, 3); // fgain / cplfleak
        push_bits(&mut bits, 0, 3); // cplsleak
        // Independent frame convsnroffste = false.
        push_bits(&mut bits, 0, 1);

        let mut bytes = bits_to_bytes(&bits, FRAME_SIZE);
        let mantissa_byte_start = bits.len().div_ceil(8);
        for (idx, byte) in bytes[mantissa_byte_start..FRAME_SIZE.saturating_sub(2)]
            .iter_mut()
            .enumerate()
        {
            *byte = if idx % 2 == 0 { 0x5A } else { 0x3C };
        }
        bytes
    }

    #[test]
    fn pcm_decoder_coupling_coordinate_preserves_subnormal_and_high_attenuation_gain() {
        let decode_rms = |master_coord_code: u32, exponent: u32, mantissa: u32| -> f64 {
            let frame = build_coupled_stereo_eac3_frame(master_coord_code, exponent, mantissa);
            let mut decoder = crate::PcmDecoder::new();
            let mut energy = 0.0f64;
            let mut count = 0usize;
            for i in 0..4 {
                let res = decoder
                    .push_access_unit(&frame)
                    .expect("synthetic coupled E-AC-3 frame should decode");
                if i >= 1 {
                    for &sample in &res.pcm.fullband_channels[0] {
                        energy += f64::from(sample) * f64::from(sample);
                        count += 1;
                    }
                }
            }
            (energy / count as f64).sqrt()
        };

        // Subnormal continuity: (15, 15, 0) must be 15/16 of (14, 0, 0), not +84 dB overloaded.
        let rms_normal_min = decode_rms(0, 14, 0);
        let rms_subnormal_max = decode_rms(0, 15, 15);
        assert!(rms_normal_min > 0.0);
        assert!(
            ((rms_subnormal_max / rms_normal_min) - (15.0 / 16.0)).abs() < 1e-5,
            "subnormal/normal RMS ratio mismatch: got {}, expected {}",
            rms_subnormal_max / rms_normal_min,
            15.0 / 16.0
        );

        // Exact zero for (15, 0, 0).
        let rms_subnormal_zero = decode_rms(0, 15, 0);
        assert_eq!(rms_subnormal_zero, 0.0);

        // High-attenuation negative shift: (14, 0, master_code=3 -> master_coord=9) must remain
        // non-zero and exactly 2^-9 below (14, 0, master_code=0).
        let rms_high_atten = decode_rms(3, 14, 0);
        assert!(rms_high_atten > 0.0);
        assert!(
            ((rms_high_atten / rms_normal_min) - 2.0_f64.powi(-9)).abs() < 1e-7,
            "high-attenuation RMS ratio mismatch: got {}, expected {}",
            rms_high_atten / rms_normal_min,
            2.0_f64.powi(-9)
        );

        // Mantissa resolution under negative shift: (10, 15, master_code=3) vs (10, 0, master_code=3)
        // must preserve the exact 31/16 ratio instead of collapsing to 1.0.
        let rms_m0 = decode_rms(3, 10, 0);
        let rms_m15 = decode_rms(3, 10, 15);
        assert!(rms_m0 > 0.0);
        assert!(
            ((rms_m15 / rms_m0) - (31.0 / 16.0)).abs() < 1e-5,
            "negative-shift mantissa RMS ratio mismatch: got {}, expected {}",
            rms_m15 / rms_m0,
            31.0 / 16.0
        );
    }

    /// Build a valid 1-block, 2/0 stereo Independent E-AC-3 syncframe with
    /// coupling active over subbands `[0, 9)` (`cplbegf = 0, cplendf = 6`,
    /// bins `37..145`). When `custom_band_struct` is `Some(bits)` (8 bits for
    /// subbands `1..9`), `cplbndstrce = 1` is written; otherwise
    /// `cplbndstrce = 0` selects `DEF_CPL_BNDSTRC` (`ncplbnd = 8`).
    fn build_stereo_coupled_eac3_frame(custom_band_struct: Option<&[bool; 8]>) -> Vec<u8> {
        const FRAME_SIZE: usize = 384;
        const CPL_BEGF: usize = 0;
        const CPL_ENDF: usize = 6;
        const NCPLSUBND: usize = 3 + CPL_ENDF - CPL_BEGF; // 9

        let ncplbnd = match custom_band_struct {
            Some(custom) => NCPLSUBND - custom.iter().filter(|&&merged| merged).count(),
            None => {
                NCPLSUBND
                    - (1..NCPLSUBND)
                        .filter(|&band| super::DEF_CPL_BNDSTRC[CPL_BEGF + band])
                        .count()
            }
        };

        let mut bits = Vec::new();
        let frmsiz = ((FRAME_SIZE / 2) - 1) as u32;

        // Syncframe header
        push_bits(&mut bits, 0x0B77, 16); // syncword
        push_bits(&mut bits, 0, 2); // strmtyp = Independent
        push_bits(&mut bits, 0, 3); // substreamid = 0
        push_bits(&mut bits, frmsiz, 11);
        push_bits(&mut bits, 0, 2); // fscod = 48 kHz
        push_bits(&mut bits, 0, 2); // numblkscod = 0 (1 block)
        push_bits(&mut bits, 2, 3); // acmod = 2 (2/0 stereo)
        push_bits(&mut bits, 0, 1); // lfeon = false
        push_bits(&mut bits, 16, 5); // bsid = 16 (E-AC-3)
        push_bits(&mut bits, 31, 5); // dialnorm = -31 dB
        push_bits(&mut bits, 0, 1); // compre = false
        push_bits(&mut bits, 0, 1); // mixmdate = false
        push_bits(&mut bits, 0, 1); // infomdate = false
        push_bits(&mut bits, 0, 1); // convsync
        push_bits(&mut bits, 0, 1); // addbsie = false

        // Audio frame header (num_blocks == 1 -> embedded exponent strategies)
        push_bits(&mut bits, 2, 2); // snroffststr = 2 (block-level per-channel SNR offset)
        push_bits(&mut bits, 0, 1); // transproce = false
        push_bits(&mut bits, 0, 1); // blkswe = false
        push_bits(&mut bits, 1, 1); // dithflage = true (explicitly disable dither)
        push_bits(&mut bits, 0, 1); // bamode = false
        push_bits(&mut bits, 0, 1); // frmfgaincode = false
        push_bits(&mut bits, 0, 1); // dbaflde = false
        push_bits(&mut bits, 0, 1); // skipflde = false
        push_bits(&mut bits, 0, 1); // spxattene = false
        push_bits(&mut bits, 1, 1); // cplinu[0] = true
        // Embedded exponent strategies: cplexpstr, chexpstr[0], chexpstr[1] = D45 (3)
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 3, 2);
        push_bits(&mut bits, 0, 1); // convexpstre = false

        // Audio block 0
        push_bits(&mut bits, 0, 1); // dithflag[0] = false
        push_bits(&mut bits, 0, 1); // dithflag[1] = false
        push_bits(&mut bits, 0, 1); // dynrnge = false
        push_bits(&mut bits, 0, 1); // spxinu = false (block 0 implies spxstre)

        // Coupling strategy (block 0, acmod == 2)
        push_bits(&mut bits, 0, 1); // ecplinu = false
        push_bits(&mut bits, 0, 1); // phsflginu = false
        push_bits(&mut bits, CPL_BEGF as u32, 4);
        push_bits(&mut bits, CPL_ENDF as u32, 4);
        if let Some(custom) = custom_band_struct {
            push_bits(&mut bits, 1, 1); // cplbndstrce = 1
            for &merged in custom {
                push_bits(&mut bits, u32::from(merged), 1);
            }
        } else {
            push_bits(&mut bits, 0, 1); // cplbndstrce = 0 (default table)
        }

        // Coupling coordinates (block 0 forces cplcoe = [true, true])
        let ch0_coords: Vec<(u32, u32)> =
            (0..ncplbnd).map(|b| (2, (4 + b as u32) & 0x0F)).collect();
        let ch1_coords: Vec<(u32, u32)> =
            (0..ncplbnd).map(|b| (2, (8 + b as u32) & 0x0F)).collect();
        push_coupling_coords_bits(&mut bits, 0, &ch0_coords);
        push_coupling_coords_bits(&mut bits, 0, &ch1_coords);

        // Rematrixing flags (block 0, acmod == 2, cpl_start_freq == 37 -> 2 bands)
        push_bits(&mut bits, 0, 1);
        push_bits(&mut bits, 0, 1);

        // Exponents (both channels in coupling -> no chbwcod)
        let cpl_groups = super::grouped_exponent_count(NCPLSUBND * 12, ExpStrategy::D45)
            .expect("D45 coupling exponent groups");
        push_bits(&mut bits, 0, 4); // cplabsexp = 0
        for _ in 0..cpl_groups {
            push_bits(&mut bits, 62, 7); // deltas (0, 0, 0)
        }
        let ch_groups = super::grouped_exponent_count(37, ExpStrategy::D45)
            .expect("D45 channel exponent groups");
        for _ in 0..2 {
            push_bits(&mut bits, 0, 4); // absexp = 0
            for _ in 0..ch_groups {
                push_bits(&mut bits, 62, 7); // deltas (0, 0, 0)
            }
            push_bits(&mut bits, 0, 2); // gainrng
        }

        // Block-level SNR offsets (snroffststr == 2)
        push_bits(&mut bits, 1, 1); // snroffste = true
        push_bits(&mut bits, 15, 6); // csnroffst = 15
        push_bits(&mut bits, 15, 4); // cplfsnroffst = 15
        push_bits(&mut bits, 15, 4); // fsnroffst[0] = 15
        push_bits(&mut bits, 15, 4); // fsnroffst[1] = 15

        // Independent frame convsnroffste = false
        push_bits(&mut bits, 0, 1);

        // Coupling leak info (first_cpl_leak == true -> no presence bit)
        push_bits(&mut bits, 0, 3); // cplfleak
        push_bits(&mut bits, 0, 3); // cplsleak

        // Deterministic non-zero mantissa payload
        let mut bytes = bits_to_bytes(&bits, FRAME_SIZE);
        let mantissa_byte_start = bits.len().div_ceil(8);
        for (idx, byte) in bytes[mantissa_byte_start..FRAME_SIZE.saturating_sub(2)]
            .iter_mut()
            .enumerate()
        {
            *byte = ((idx.wrapping_mul(53).wrapping_add(0x5A)) & 0xFF) as u8;
        }
        bytes
    }

    #[test]
    fn persistent_pcm_decoder_resets_coupling_band_struct_across_frames() {
        // Frame 0 uses a custom coupling band structure merging all subbands
        // (ncplbnd = 1), while Frame 1 omits cplbndstrc (cplbndstrce = 0) and
        // expects DEF_CPL_BNDSTRC (ncplbnd = 8).
        let custom_frame = build_stereo_coupled_eac3_frame(Some(&[true; 8]));
        let default_frame = build_stereo_coupled_eac3_frame(None);

        let mut persistent = crate::PcmDecoder::new();
        persistent
            .push_access_unit(&custom_frame)
            .expect("custom cplbndstrce=1 frame should decode");
        let persistent_first = persistent
            .push_access_unit(&default_frame)
            .expect("default cplbndstrce=0 frame should decode after custom frame");
        let persistent_second = persistent
            .push_access_unit(&default_frame)
            .expect("second default frame should decode in persistent decoder");

        let mut fresh = crate::PcmDecoder::new();
        let fresh_first = fresh
            .push_access_unit(&default_frame)
            .expect("default frame should decode in fresh decoder");
        let fresh_second = fresh
            .push_access_unit(&default_frame)
            .expect("second default frame should decode in fresh decoder");

        let rms = |samples: &[f32]| -> f64 {
            let sum_sq: f64 = samples.iter().map(|&s| f64::from(s) * f64::from(s)).sum();
            (sum_sq / samples.len().max(1) as f64).sqrt()
        };
        for ch in 0..2 {
            assert!(
                rms(&persistent_first.pcm.fullband_channels[ch]) > 1e-3,
                "channel {ch} must carry active decoded audio after custom->default transition"
            );
            assert!(
                rms(&fresh_first.pcm.fullband_channels[ch]) > 1e-3,
                "fresh reference channel {ch} must carry active decoded audio"
            );
        }

        // After the first default frame aligns IMDCT overlap-add state, the
        // persistent decoder must match the fresh decoder bit-for-bit.
        assert_eq!(
            persistent_second.pcm.fullband_channels, fresh_second.pcm.fullband_channels,
            "persistent decoder default-band frame must match fresh control decoder bit-for-bit"
        );
    }

    #[test]
    fn read_coupling_strategy_resets_band_struct_on_block_zero_even_when_disabled() {
        let mut frame0 = single_block_audio_frame(2, true);
        frame0.coupling_strategy_updates = vec![true];
        frame0.coupling_in_use = vec![true];

        let mut state = BlockSyntaxState::new(2, false, 0);

        // Frame 0, block 0: custom band structure merges all 8 subbands (ncplbnd = 1).
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 6, 4); // cplendf = 6 -> ncplsubnd = 9
        push_bits(&mut bits, 1, 1); // cplbndstrce = 1
        for _ in 0..8 {
            push_bits(&mut bits, 1, 1); // merge every subband -> ncplbnd = 1
        }
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 0, 2, 2, &frame0, &mut state)
            .expect("frame 0 block 0 strategy should parse");
        assert_eq!(state.ncplbnd, 1);
        assert_ne!(state.cpl_band_struct, super::DEF_CPL_BNDSTRC);

        // Frame 1: block 0 disables coupling, block 1 enables coupling with cplbndstrce = 0,
        // block 2 sends a narrow custom range, block 3 expands range with cplbndstrce = 0.
        let mut frame1 = single_block_audio_frame(2, true);
        frame1.coupling_strategy_updates = vec![true, true, true, true];
        frame1.coupling_in_use = vec![false, true, true, true];

        // Block 0 (cplinu = 0): must still reset cpl_band_struct to DEF_CPL_BNDSTRC.
        let mut reader = super::BitReader::new(&[]);
        super::read_coupling_strategy(&mut reader, 0, 2, 2, &frame1, &mut state)
            .expect("frame 1 block 0 disabled strategy should succeed");
        assert_eq!(state.cpl_band_struct, super::DEF_CPL_BNDSTRC);

        // Block 1 (cplinu = 1, cplbndstrce = 0): must use DEF_CPL_BNDSTRC (ncplbnd = 8).
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 6, 4); // cplendf = 6 -> ncplsubnd = 9
        push_bits(&mut bits, 0, 1); // cplbndstrce = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 1, 2, 2, &frame1, &mut state)
            .expect("frame 1 block 1 strategy should parse");
        assert_eq!(state.cpl_band_struct, super::DEF_CPL_BNDSTRC);
        assert_eq!(state.ncplbnd, 8);

        // Block 2: narrow custom band structure on subbands [0, 3) (indices 1, 2 -> true).
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 0, 4); // cplendf = 0 -> ncplsubnd = 3
        push_bits(&mut bits, 1, 1); // cplbndstrce = 1
        push_bits(&mut bits, 1, 1); // index 1 merged
        push_bits(&mut bits, 1, 1); // index 2 merged -> ncplbnd = 1
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 2, 2, 2, &frame1, &mut state)
            .expect("frame 1 block 2 custom strategy should parse");
        assert_eq!(state.ncplbnd, 1);

        // Block 3: expands range to [0, 9) with cplbndstrce = 0. Indices 1..3 reuse
        // block 2's custom entries (true, true) while indices 3..9 hold DEF_CPL_BNDSTRC
        // (only index 8 is true) -> ncplbnd = 9 - 3 = 6.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // ecplinu = 0
        push_bits(&mut bits, 0, 1); // phsflginu = 0
        push_bits(&mut bits, 0, 4); // cplbegf = 0
        push_bits(&mut bits, 6, 4); // cplendf = 6 -> ncplsubnd = 9
        push_bits(&mut bits, 0, 1); // cplbndstrce = 0
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_coupling_strategy(&mut reader, 3, 2, 2, &frame1, &mut state)
            .expect("frame 1 block 3 expanded strategy should parse");
        assert_eq!(state.ncplbnd, 6);

        // Verify reset_for_new_frame restores both tables and coordinate/leak flags.
        state.first_cpl_coords.fill(false);
        state.first_cpl_leak = false;
        state.first_spx_coords.fill(false);
        state.spx_band_struct = [true; super::SPX_MAX_SUBBANDS];
        state.reset_for_new_frame();
        assert!(state.first_cpl_coords.iter().all(|&f| f));
        assert!(state.first_cpl_leak);
        assert!(state.first_spx_coords.iter().all(|&f| f));
        assert_eq!(state.cpl_band_struct, super::DEF_CPL_BNDSTRC);
        assert_eq!(state.spx_band_struct, super::DEF_SPX_BNDSTRC);
    }

    #[test]
    fn read_spx_resets_band_struct_on_block_zero_even_when_disabled() {
        let mut state = BlockSyntaxState::new(1, false, 0);

        // Helper to push an SPX block for mono (channel_mode = 1) with
        // begin_subbnd = 6 (spxbegf = 4), end_subbnd = 15 (spxendf = 6).
        // When `custom_merges` is Some, writes spxbndstrce = 1 + 8 merge bits;
        // otherwise writes spxbndstrce = 0. Also writes `spxcoe = 1` when
        // `send_coords_flag` is true.
        let push_spx_block = |bits: &mut Vec<bool>,
                              block: usize,
                              custom_merges: Option<[bool; 8]>,
                              nspxbnds: usize,
                              send_coords_flag: bool| {
            if block > 0 {
                push_bits(bits, 1, 1); // spxstre = 1
            }
            push_bits(bits, 1, 1); // spxinu = 1
            push_bits(bits, 0, 2); // dst_start_code = 0 -> dst_start_freq = 25
            push_bits(bits, 4, 3); // spxbegf = 4 -> begin_subbnd = 6
            push_bits(bits, 6, 3); // spxendf = 6 -> end_subbnd = 15
            if let Some(merges) = custom_merges {
                push_bits(bits, 1, 1); // spxbndstrce = 1
                for merged in merges {
                    push_bits(bits, u32::from(merged), 1);
                }
            } else {
                push_bits(bits, 0, 1); // spxbndstrce = 0
            }
            if send_coords_flag {
                push_bits(bits, 1, 1); // spxcoe = 1
            }
            push_bits(bits, 16, 5); // spxblnd
            push_bits(bits, 0, 2); // mstrspxco
            for _ in 0..nspxbnds {
                push_bits(bits, 4, 4); // spxcoexp
                push_bits(bits, 0, 2); // spxcomant
            }
        };

        // Frame 0, block 0: custom SPX band structure merges all 8 subbands -> nspxbnds = 1.
        let mut bits = Vec::new();
        push_spx_block(&mut bits, 0, Some([true; 8]), 1, false);
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_spx(&mut reader, 0, 1, 1, &mut state)
            .expect("frame 0 block 0 custom SPX should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.nspxbnds, 1);
        assert_ne!(state.spx_band_struct, super::DEF_SPX_BNDSTRC);

        // Frame 1, block 0: spxinu = 0 (disabled). Must still reset spx_band_struct.
        let mut bits = Vec::new();
        push_bits(&mut bits, 0, 1); // spxinu = 0
        let bytes = bits_to_bytes(&bits, 1);
        let mut reader = super::BitReader::new(&bytes);
        super::read_spx(&mut reader, 0, 1, 1, &mut state)
            .expect("frame 1 block 0 disabled SPX should parse");
        assert!(!state.spx_in_use);
        assert_eq!(state.spx_band_struct, super::DEF_SPX_BNDSTRC);

        // Frame 1, block 1: spxstre = 1, spxinu = 1, spxbndstrce = 0.
        // DEF_SPX_BNDSTRC[7..15] has true at indices 8, 10, 12, 14 -> 4 merges -> nspxbnds = 5.
        let mut bits = Vec::new();
        push_spx_block(&mut bits, 1, None, 5, false);
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_spx(&mut reader, 1, 1, 1, &mut state)
            .expect("frame 1 block 1 default SPX should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.spx_band_struct, super::DEF_SPX_BNDSTRC);
        assert_eq!(state.nspxbnds, 5);

        // Frame 1, block 2: custom spxbndstrce = 1 merges all subbands -> nspxbnds = 1.
        let mut bits = Vec::new();
        push_spx_block(&mut bits, 2, Some([true; 8]), 1, true);
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_spx(&mut reader, 2, 1, 1, &mut state)
            .expect("frame 1 block 2 custom SPX should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.nspxbnds, 1);

        // Frame 1, block 3: spxbndstrce = 0 must preserve block 2's intra-frame custom table.
        let mut bits = Vec::new();
        push_spx_block(&mut bits, 3, None, 1, true);
        let bytes = bits_to_bytes(&bits, bits.len().div_ceil(8));
        let mut reader = super::BitReader::new(&bytes);
        super::read_spx(&mut reader, 3, 1, 1, &mut state)
            .expect("frame 1 block 3 intra-frame reuse SPX should parse");
        assert_eq!(reader.position(), bits.len());
        assert_eq!(state.nspxbnds, 1);
    }
}
